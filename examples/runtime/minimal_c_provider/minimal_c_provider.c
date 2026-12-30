/*
 * Minimal MSix runtime provider in plain C (C11). A template for applications whose
 * supported extension interface is C, or that cannot use the C++ provider kit.
 *
 * Offers: the root table, msix.entity.remote, msix.local.observe, and (test builds only,
 * MINIMAL_PROVIDER_TEST_CONTROL=1) msix.test.control, where the actions a C host cannot
 * perform return E_UNSUPPORTED and the conformance suite skips those scenarios.
 *
 * Rules it follows, with the ABI spec section:
 *   one instance; open on the presentation thread; thread checks (§3.1, §5.2)
 *   required consumer callbacks (§6.2); struct_size minimum and reporting (§4.2)
 *   (world, slot) never reused: one slot counter for the instance (§7.3)
 *   handles invalidated before WORLD_LOST (§6.3); no callback from inside a consumer call:
 *   callbacks are only delivered by host actions (frames, test control) (§5.4)
 *   stop inside a callback is deferred to the end of the outermost dispatch (§6.4)
 *
 * Replace the "application" functions (app_spawn, app_move, app_despawn, app_local_pose)
 * with calls into the real application's documented API.
 */
#include "msix/runtime/msix_rt_abi.h"
#include "msix/runtime/msix_rt_abi_testing.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <math.h>
#include <string.h>

#ifndef MINIMAL_PROVIDER_TEST_CONTROL
#define MINIMAL_PROVIDER_TEST_CONTROL 0
#endif

/* Deliberately broken variants, used only to prove that the conformance suite detects
 * violations (tests/runtime/CMakeLists.txt). 0 = correct provider. */
#ifndef MINIMAL_PROVIDER_BUG
#define MINIMAL_PROVIDER_BUG 0
#endif
#define BUG_SLOT_REUSE 1         /* slots reused: (world, slot) pairs repeat */
#define BUG_NO_THREAD_CHECK 2    /* wrong-thread calls accepted */
#define BUG_KEEP_ON_RELOAD 3     /* world loss keeps entities and handles alive */
#define BUG_CALLBACK_AFTER_STOP 4 /* stop does not stop callbacks */
#define BUG_NO_SIZE_CHECK 5      /* create ignores struct_size */

#define CAPACITY 32u

/* ---- the "application" (replace with the real API) ---------------------------------- */

typedef struct app_object {
    int used;
    msix_rt_pose pose;
} app_object;

static app_object g_objects[CAPACITY];

static int app_spawn(const msix_rt_pose* pose) { /* returns an object index or -1 */
    for (int i = 0; i < (int)CAPACITY; ++i)
        if (!g_objects[i].used) {
            g_objects[i].used = 1;
            g_objects[i].pose = *pose;
            return i;
        }
    return -1;
}
static void app_move(int object, const msix_rt_pose* pose) { g_objects[object].pose = *pose; }
static void app_despawn(int object) { g_objects[object].used = 0; }
static msix_rt_pose app_local_pose(void) {
    msix_rt_pose p;
    memset(&p, 0, sizeof p);
    p.position.x = 1.0;
    p.position.y = 2.0;
    p.orientation.w = 1.f;
    return p;
}

/* ---- provider state ----------------------------------------------------------------- */

typedef struct entity {
    uint64_t slot; /* 0 = free */
    uint64_t world;
    int object;
} entity;

typedef struct provider {
    msix_rt_provider root;
    msix_rt_entity_remote_api remote;
    msix_rt_local_observe_api observe;
    msix_rt_test_control_api test;
    const msix_rt_consumer* consumer;
    DWORD thread;
    int open, started, stop_pending, dispatch_depth, in_host_event;
    uint64_t world, last_world, next_slot, frame_index;
    uint64_t delivered, after_stop;
    entity entities[CAPACITY];
} provider;

static provider g;

static int on_thread(void) {
#if MINIMAL_PROVIDER_BUG == BUG_NO_THREAD_CHECK
    return 1;
#else
    return GetCurrentThreadId() == g.thread;
#endif
}

static uint64_t now_us(void) {
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c);
    QueryPerformanceFrequency(&f);
    return (uint64_t)(c.QuadPart / f.QuadPart) * 1000000u +
           (uint64_t)(c.QuadPart % f.QuadPart) * 1000000u / (uint64_t)f.QuadPart;
}

/* Valid input pose: finite, within the world bounds, unit quaternion (spec §7.3). */
#define WORLD_BOUND_M 1.0e7
static int finite_pose(const msix_rt_pose* p) {
    const msix_rt_quatf* o = &p->orientation;
    double n;
    if (!(isfinite(p->position.x) && isfinite(p->position.y) && isfinite(p->position.z) && isfinite(o->x) &&
          isfinite(o->y) && isfinite(o->z) && isfinite(o->w)))
        return 0;
    if (fabs(p->position.x) > WORLD_BOUND_M || fabs(p->position.y) > WORLD_BOUND_M || fabs(p->position.z) > WORLD_BOUND_M)
        return 0;
    n = (double)o->x * o->x + (double)o->y * o->y + (double)o->z * o->z + (double)o->w * o->w;
    return fabs(n - 1.0) <= 2e-3;
}

static entity* find_entity(msix_rt_entity_handle h) {
    if (h.world == 0 || h.world != g.world)
        return NULL;
    for (uint32_t i = 0; i < CAPACITY; ++i)
        if (g.entities[i].slot == h.slot && h.slot != 0 && g.entities[i].world == h.world)
            return &g.entities[i];
    return NULL;
}

static uint32_t live_entities(void) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < CAPACITY; ++i)
        n += g.entities[i].slot != 0 && g.entities[i].world == g.world;
    return n;
}

static void release_all(void) {
    for (uint32_t i = 0; i < CAPACITY; ++i)
        if (g.entities[i].slot != 0) {
            app_despawn(g.entities[i].object);
            memset(&g.entities[i], 0, sizeof g.entities[i]);
        }
}

static void do_stop(void) {
    g.stop_pending = 0;
    if (!g.started)
        return;
#if MINIMAL_PROVIDER_BUG != BUG_CALLBACK_AFTER_STOP
    g.started = 0;
    release_all();
    g.consumer = NULL;
#endif
}

/* Every consumer callback goes through here: counts, host-event context, deferred stop. */
static void begin_dispatch(int host_event) {
    ++g.dispatch_depth;
    g.in_host_event = host_event;
    ++g.delivered;
    if (!g.started)
        ++g.after_stop;
}
static void end_dispatch(void) {
    g.in_host_event = 0;
    if (--g.dispatch_depth == 0 && g.stop_pending)
        do_stop();
}

static void deliver_host_event(uint32_t type, uint64_t world) {
    msix_rt_host_event e;
    if (!g.started || g.dispatch_depth > 0) /* never nested; host actions are top level */
        return;
    memset(&e, 0, sizeof e);
    e.struct_size = sizeof e;
    e.type = type;
    e.world = world;
    begin_dispatch(1);
    g.consumer->on_host_event(g.consumer->self, &e);
    end_dispatch();
}

/* Host side: world transitions (presentation thread, outside consumer calls). */
static void host_world_lost(void) {
    uint64_t expired = g.world;
    if (g.world == 0)
        return;
#if MINIMAL_PROVIDER_BUG != BUG_KEEP_ON_RELOAD
    release_all(); /* release while the context is valid, handles become stale */
#endif
    g.world = 0;
    deliver_host_event(MSIX_RT_EVENT_WORLD_LOST, expired);
}
static void host_world_ready(void) {
    if (g.world != 0)
        return;
    g.world = ++g.last_world;
    deliver_host_event(MSIX_RT_EVENT_WORLD_READY, g.world);
}
static void host_frame(void) {
    msix_rt_frame_info f;
    if (!g.started || g.dispatch_depth > 0)
        return;
    memset(&f, 0, sizeof f);
    f.struct_size = sizeof f;
    f.frame_index = ++g.frame_index;
    f.now_us = now_us();
    f.world = g.world;
    f.delta_us = 16667;
    begin_dispatch(0);
    g.consumer->on_frame(g.consumer->self, &f);
    end_dispatch();
}

/* ---- msix.entity.remote ------------------------------------------------------------- */

static const char k_archetype[] = "sixm.marker";

static msix_rt_result MSIX_RT_CALL enumerate_archetypes(void* self, msix_rt_archetype_info* items, uint32_t capacity,
                                                        uint32_t stride, uint32_t* count) {
    (void)self;
    if (!on_thread())
        return MSIX_RT_E_WRONG_THREAD;
    if (count == NULL)
        return MSIX_RT_E_INVALID_ARGUMENT;
    if (items == NULL) {
        *count = 1;
        return MSIX_RT_OK;
    }
    *count = 0;
    if (stride < sizeof(msix_rt_archetype_info))
        return MSIX_RT_E_STRUCT_SIZE;
    if (capacity < 1)
        return MSIX_RT_INCOMPLETE;
    memset(items, 0, stride);
    items->struct_size = sizeof(msix_rt_archetype_info);
    items->id.data = k_archetype;
    items->id.size = sizeof k_archetype - 1;
    *count = 1;
    return MSIX_RT_OK;
}

static msix_rt_result MSIX_RT_CALL create(void* self, const msix_rt_entity_create_info* info,
                                         msix_rt_entity_handle* out) {
    (void)self;
    if (out != NULL)
        memset(out, 0, sizeof *out);
    if (!on_thread())
        return MSIX_RT_E_WRONG_THREAD;
    if (info == NULL || out == NULL)
        return MSIX_RT_E_INVALID_ARGUMENT;
#if MINIMAL_PROVIDER_BUG != BUG_NO_SIZE_CHECK
    if (info->struct_size < sizeof(msix_rt_entity_create_info))
        return MSIX_RT_E_STRUCT_SIZE;
#endif
    if (!g.started || g.in_host_event)
        return MSIX_RT_E_WRONG_STATE;
    if (g.world == 0)
        return MSIX_RT_E_WORLD_UNAVAILABLE;
    if (info->archetype.data == NULL && info->archetype.size != 0)
        return MSIX_RT_E_INVALID_ARGUMENT;
    if (info->role != MSIX_RT_ROLE_REMOTE || info->archetype.size != sizeof k_archetype - 1 ||
        info->archetype.data == NULL || memcmp(info->archetype.data, k_archetype, sizeof k_archetype - 1) != 0)
        return MSIX_RT_E_UNSUPPORTED;
    if (!finite_pose(&info->pose))
        return MSIX_RT_E_INVALID_ARGUMENT;
    if (info->asset != 0)
        return MSIX_RT_E_NOT_FOUND; /* no asset capability */
    for (uint32_t i = 0; i < CAPACITY; ++i) {
        if (g.entities[i].slot == 0) {
            int object = app_spawn(&info->pose);
            if (object < 0)
                return MSIX_RT_E_CAPACITY;
#if MINIMAL_PROVIDER_BUG == BUG_SLOT_REUSE
            g.entities[i].slot = i + 1;
#else
            g.entities[i].slot = ++g.next_slot; /* never reused during the instance */
#endif
            g.entities[i].world = g.world;
            g.entities[i].object = object;
            out->world = g.world;
            out->slot = g.entities[i].slot;
            return MSIX_RT_OK;
        }
    }
    return MSIX_RT_E_CAPACITY;
}

static msix_rt_result MSIX_RT_CALL present(void* self, const msix_rt_entity_state* states, uint32_t count,
                                          uint32_t stride, uint32_t* out_skipped) {
    uint32_t skipped = 0;
    (void)self;
    if (out_skipped != NULL)
        *out_skipped = 0;
    if (!on_thread())
        return MSIX_RT_E_WRONG_THREAD;
    if (count > 0 && states == NULL)
        return MSIX_RT_E_INVALID_ARGUMENT;
    if (!g.started || g.in_host_event)
        return MSIX_RT_E_WRONG_STATE;
    if (count > 0 && stride < sizeof(msix_rt_entity_state))
        return MSIX_RT_E_STRUCT_SIZE;
    if (g.world == 0)
        return MSIX_RT_E_WORLD_UNAVAILABLE;
    for (uint32_t i = 0; i < count; ++i) {
        const msix_rt_entity_state* s = (const msix_rt_entity_state*)((const char*)states + (size_t)i * stride);
        entity* e = s->struct_size == stride ? find_entity(s->handle) : NULL;
        if (e == NULL || !finite_pose(&s->pose)) {
            ++skipped;
            continue;
        }
        app_move(e->object, &s->pose);
    }
    if (out_skipped != NULL)
        *out_skipped = skipped;
    return MSIX_RT_OK;
}

static msix_rt_result MSIX_RT_CALL retire(void* self, msix_rt_entity_handle handle) {
    entity* e;
    (void)self;
    if (!on_thread())
        return MSIX_RT_E_WRONG_THREAD;
    e = find_entity(handle);
    if (e == NULL)
        return MSIX_RT_E_STALE_HANDLE;
    app_despawn(e->object);
    memset(e, 0, sizeof *e);
    return MSIX_RT_OK;
}

static uint32_t MSIX_RT_CALL live_count(void* self) {
    (void)self;
    return on_thread() ? live_entities() : 0;
}

/* ---- msix.local.observe -------------------------------------------------------------- */

static msix_rt_result MSIX_RT_CALL observe_local(void* self, msix_rt_local_observation* out) {
    (void)self;
    if (!on_thread())
        return MSIX_RT_E_WRONG_THREAD;
    if (out == NULL)
        return MSIX_RT_E_INVALID_ARGUMENT;
    if (out->struct_size < sizeof(msix_rt_local_observation))
        return MSIX_RT_E_STRUCT_SIZE;
    if (!g.started || g.in_host_event)
        return MSIX_RT_E_WRONG_STATE;
    if (g.world == 0)
        return MSIX_RT_E_WORLD_UNAVAILABLE;
    memset(out, 0, sizeof *out);
    out->struct_size = sizeof *out;
    out->world = g.world;
    out->capture_time_us = now_us();
    out->pose = app_local_pose();
    return MSIX_RT_OK;
}

/* ---- msix.test.control (test builds only) ----------------------------------------------- */

static msix_rt_result MSIX_RT_CALL t_pump_frames(void* s, uint32_t n) {
    (void)s;
    if (!on_thread())
        return MSIX_RT_E_WRONG_THREAD;
    for (uint32_t i = 0; i < n; ++i)
        host_frame();
    return MSIX_RT_OK;
}
static msix_rt_result MSIX_RT_CALL t_unload(void* s) {
    (void)s;
    if (!on_thread())
        return MSIX_RT_E_WRONG_THREAD;
    host_world_lost();
    return MSIX_RT_OK;
}
static msix_rt_result MSIX_RT_CALL t_load(void* s) {
    (void)s;
    if (!on_thread())
        return MSIX_RT_E_WRONG_THREAD;
    host_world_ready();
    return MSIX_RT_OK;
}
static msix_rt_result MSIX_RT_CALL t_reload(void* s) {
    msix_rt_result r = t_unload(s);
    return r == MSIX_RT_OK ? t_load(s) : r;
}
static msix_rt_result MSIX_RT_CALL t_destroy_entity(void* s, msix_rt_entity_handle h, msix_rt_result reason) {
    entity* e;
    (void)s;
    if (!on_thread())
        return MSIX_RT_E_WRONG_THREAD;
    e = find_entity(h);
    if (e == NULL)
        return MSIX_RT_E_STALE_HANDLE;
    app_despawn(e->object); /* the host destroys its own object */
    memset(e, 0, sizeof *e); /* stale before the callback */
    if (g.started && g.dispatch_depth == 0 && g.consumer->on_entity_lost != NULL) {
        begin_dispatch(1);
        g.consumer->on_entity_lost(g.consumer->self, h, reason);
        end_dispatch();
    }
    return MSIX_RT_OK;
}
static msix_rt_result MSIX_RT_CALL t_unsupported_u32(void* s, uint32_t v) {
    (void)s;
    (void)v;
    return MSIX_RT_E_UNSUPPORTED;
}
static msix_rt_result MSIX_RT_CALL t_unsupported(void* s) {
    (void)s;
    return MSIX_RT_E_UNSUPPORTED;
}
static msix_rt_result MSIX_RT_CALL t_unsupported_fail(void* s, msix_rt_result r) {
    (void)s;
    (void)r;
    return MSIX_RT_E_UNSUPPORTED;
}
static msix_rt_result MSIX_RT_CALL t_unsupported_input(void* s, const msix_rt_input_event* e, uint32_t n, uint32_t st) {
    (void)s;
    (void)e;
    (void)n;
    (void)st;
    return MSIX_RT_E_UNSUPPORTED;
}
static msix_rt_result MSIX_RT_CALL t_unsupported_sv(void* s, msix_rt_string_view id) {
    (void)s;
    (void)id;
    return MSIX_RT_E_UNSUPPORTED;
}
static msix_rt_result MSIX_RT_CALL t_stats(void* s, msix_rt_test_stats* out) {
    (void)s;
    if (out == NULL)
        return MSIX_RT_E_INVALID_ARGUMENT;
    if (out->struct_size < sizeof(msix_rt_test_stats))
        return MSIX_RT_E_STRUCT_SIZE;
    memset(out, 0, sizeof *out);
    out->struct_size = sizeof *out;
    out->callbacks_delivered = g.delivered;
    out->callbacks_after_stop = g.after_stop;
    {
        uint64_t held = 0; /* every occupied slot, whatever its world: orphans count */
        for (uint32_t i = 0; i < CAPACITY; ++i)
            held += g.entities[i].slot != 0;
        out->live_entities = held;
    }
    return MSIX_RT_OK;
}

/* ---- root ---------------------------------------------------------------------------- */

static const char k_name[] = "msix.example.minimal-c";

static msix_rt_result MSIX_RT_CALL describe(void* self, msix_rt_provider_info* out) {
    (void)self;
    if (out == NULL)
        return MSIX_RT_E_INVALID_ARGUMENT;
    if (out->struct_size < sizeof(msix_rt_provider_info))
        return MSIX_RT_E_STRUCT_SIZE;
    memset(out, 0, sizeof *out);
    out->struct_size = sizeof *out;
    out->abi_version = MSIX_RT_ABI_VERSION;
    out->name.data = k_name;
    out->name.size = sizeof k_name - 1;
    out->version.data = "0.1.0";
    out->version.size = 5;
    out->application.data = "minimal C example";
    out->application.size = 17;
    out->presentation_thread_id = g.thread;
    out->max_entities = CAPACITY;
    return MSIX_RT_OK;
}

static int id_is(msix_rt_string_view id, const char* s) {
    size_t n = strlen(s);
    return id.size == n && id.data != NULL && memcmp(id.data, s, n) == 0;
}

static msix_rt_result MSIX_RT_CALL query_capability(void* self, msix_rt_string_view id, uint32_t version,
                                                   const void** out) {
    (void)self;
    if (out == NULL)
        return MSIX_RT_E_INVALID_ARGUMENT;
    *out = NULL;
    if (!on_thread())
        return MSIX_RT_E_WRONG_THREAD;
    if (id_is(id, MSIX_RT_CAP_ENTITY_REMOTE) && version <= g.remote.version)
        *out = &g.remote;
    else if (id_is(id, MSIX_RT_CAP_LOCAL_OBSERVE) && version <= g.observe.version)
        *out = &g.observe;
    else if (MINIMAL_PROVIDER_TEST_CONTROL && id_is(id, MSIX_RT_CAP_TEST_CONTROL) && version <= g.test.version)
        *out = &g.test;
    return *out != NULL ? MSIX_RT_OK : MSIX_RT_E_UNSUPPORTED;
}

static msix_rt_result MSIX_RT_CALL start(void* self, const msix_rt_consumer* c) {
    (void)self;
    if (!on_thread())
        return MSIX_RT_E_WRONG_THREAD;
    if (c == NULL)
        return MSIX_RT_E_INVALID_ARGUMENT;
    if (c->struct_size < sizeof(msix_rt_consumer))
        return MSIX_RT_E_STRUCT_SIZE;
    if (g.started)
        return MSIX_RT_E_WRONG_STATE;
    if (c->on_host_event == NULL || c->on_frame == NULL)
        return MSIX_RT_E_INVALID_ARGUMENT;
    g.consumer = c;
    g.started = 1;
    return MSIX_RT_OK;
}

static void MSIX_RT_CALL stop(void* self) {
    (void)self;
    if (!on_thread() || !g.started)
        return;
    if (g.dispatch_depth > 0)
        g.stop_pending = 1;
    else
        do_stop();
}

static void MSIX_RT_CALL close_provider(void* self) {
    (void)self;
    if (!on_thread() || g.dispatch_depth > 0)
        return; /* wrong thread or re-entrant teardown: ignored */
    do_stop();
    g.open = 0;
}

static uint64_t MSIX_RT_CALL provider_now_us(void* self) {
    (void)self;
    return now_us();
}
static uint64_t MSIX_RT_CALL current_world(void* self) {
    (void)self;
    return on_thread() ? g.world : 0;
}
static void MSIX_RT_CALL request_frame(void* self) { (void)self; } /* this host never pauses */
static uint32_t MSIX_RT_CALL is_presentation_thread(void* self) {
    (void)self;
    return (uint32_t)on_thread();
}

MSIX_RT_PROVIDER_EXPORT msix_rt_result MSIX_RT_CALL msix_rt_provider_open(const msix_rt_open_info* info,
                                                                          msix_rt_open_result* result) {
    if (result == NULL)
        return MSIX_RT_E_INVALID_ARGUMENT;
    if (result->struct_size < sizeof(msix_rt_open_result))
        return MSIX_RT_E_STRUCT_SIZE;
    result->struct_size = sizeof *result; /* min(caller, callee) */
    result->abi_version = MSIX_RT_ABI_VERSION;
    result->provider = NULL;
    if (info == NULL)
        return MSIX_RT_E_INVALID_ARGUMENT;
    if (info->struct_size < sizeof(msix_rt_open_info))
        return MSIX_RT_E_STRUCT_SIZE;
    if (info->abi_version_min > info->abi_version_max)
        return MSIX_RT_E_INVALID_ARGUMENT;
    if (MSIX_RT_ABI_VERSION < info->abi_version_min || MSIX_RT_ABI_VERSION > info->abi_version_max)
        return MSIX_RT_E_VERSION_MISMATCH;
    if (g.open)
        return MSIX_RT_E_CAPACITY;

    /* Keep the slot and world counters across instances: (world, slot) pairs stay unique
     * for the module's lifetime, which is stricter than the per-instance rule. */
    {
        uint64_t next_slot = g.next_slot, last_world = g.last_world;
        memset(&g, 0, sizeof g);
        g.next_slot = next_slot;
        g.last_world = last_world;
    }
    memset(g_objects, 0, sizeof g_objects);
    g.open = 1;
    g.thread = GetCurrentThreadId();

    g.remote.struct_size = sizeof g.remote;
    g.remote.version = MSIX_RT_CAP_ENTITY_REMOTE_VERSION;
    g.remote.enumerate_archetypes = enumerate_archetypes;
    g.remote.create = create;
    g.remote.present = present;
    g.remote.retire = retire;
    g.remote.live_count = live_count;

    g.observe.struct_size = sizeof g.observe;
    g.observe.version = MSIX_RT_CAP_LOCAL_OBSERVE_VERSION;
    g.observe.observe_local = observe_local;

    g.test.struct_size = sizeof g.test;
    g.test.version = MSIX_RT_CAP_TEST_CONTROL_VERSION;
    g.test.pump_frames = t_pump_frames;
    g.test.reload_world = t_reload;
    g.test.unload_world = t_unload;
    g.test.load_world = t_load;
    g.test.destroy_entity = t_destroy_entity;
    g.test.set_async_creation = t_unsupported_u32;
    g.test.complete_creations = t_unsupported;
    g.test.fail_next_creation = t_unsupported_fail;
    g.test.lose_world_during_next_call = t_unsupported;
    g.test.set_paused = t_unsupported_u32;
    g.test.post_input = t_unsupported_input;
    g.test.pump_input = t_unsupported;
    g.test.render_frames = t_unsupported_u32;
    g.test.simulate_device_loss = t_unsupported;
    g.test.stats = t_stats;
    g.test.lose_capability = t_unsupported_sv;
    g.test.request_exit = t_unsupported;
    g.test.force_stop = t_unsupported;

    g.root.struct_size = sizeof g.root;
    g.root.abi_version = MSIX_RT_ABI_VERSION;
    g.root.describe = describe;
    g.root.query_capability = query_capability;
    g.root.start = start;
    g.root.stop = stop;
    g.root.close = close_provider;
    g.root.now_us = provider_now_us;
    g.root.current_world = current_world;
    g.root.request_frame = request_frame;
    g.root.is_presentation_thread = is_presentation_thread;

    g.world = ++g.last_world; /* the application's world is already loaded */
    result->provider = &g.root;
    return MSIX_RT_OK;
}
