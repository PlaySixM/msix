/*
 * Minimal provider written in C (C11), built as a DLL. It proves that the header is usable
 * from C and exercises negotiation, struct-size checks, thread affinity, two-call
 * enumeration and generation-scoped handles across a real module boundary. It is a test
 * fixture for ABI 0.1, not a runtime implementation.
 */
#include "msix/runtime/msix_rt_abi.h"

#include "abi_golden.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <math.h>
#include <string.h>

#define FIXTURE_CAPACITY 4u

static const char k_archetype[] = "sixm.marker";

typedef struct fixture_slot {
    uint64_t slot; /* 0 = free */
    msix_rt_pose pose;
} fixture_slot;

typedef struct fixture {
    msix_rt_provider root;
    msix_rt_entity_remote_api remote;
    const msix_rt_consumer* consumer;
    uint32_t thread_id;
    uint32_t open;
    uint32_t started;
    uint64_t world;
    uint64_t last_world;
    uint64_t next_slot;
    uint32_t dispatch_depth; /* > 0 while a consumer callback runs */
    uint32_t stop_pending;   /* stop requested from inside a callback (spec §6.4) */
    fixture_slot slots[FIXTURE_CAPACITY];
} fixture;

static fixture g_fixture;

static void do_stop(fixture* f);

static int on_thread(const fixture* f) { return GetCurrentThreadId() == f->thread_id; }

static int sv_equals(msix_rt_string_view a, const char* b) {
    size_t n = strlen(b);
    return a.size == n && (n == 0 || (a.data != NULL && memcmp(a.data, b, n) == 0));
}

static msix_rt_string_view sv(const char* text) {
    msix_rt_string_view v;
    v.data = text;
    v.size = strlen(text);
    return v;
}

static fixture_slot* find_live(fixture* f, msix_rt_entity_handle h) {
    uint32_t i;
    if (h.world == 0 || h.world != f->world)
        return NULL;
    for (i = 0; i < FIXTURE_CAPACITY; ++i)
        if (f->slots[i].slot != 0 && f->slots[i].slot == h.slot)
            return &f->slots[i];
    return NULL;
}

static int pose_valid(const msix_rt_pose* p) {
    return isfinite(p->position.x) && isfinite(p->position.y) && isfinite(p->position.z) &&
           isfinite(p->orientation.x) && isfinite(p->orientation.y) && isfinite(p->orientation.z) &&
           isfinite(p->orientation.w);
}

static void forget_all(fixture* f) { memset(f->slots, 0, sizeof f->slots); }

static void notify(fixture* f, uint32_t type, uint64_t world) {
    msix_rt_host_event e;
    if (f->consumer == NULL || !MSIX_RT_HAS_FUNCTION(f->consumer, msix_rt_consumer, on_host_event))
        return;
    memset(&e, 0, sizeof e);
    e.struct_size = (uint32_t)sizeof e;
    e.type = type;
    e.world = world;
    ++f->dispatch_depth;
    f->consumer->on_host_event(f->consumer->self, &e);
    --f->dispatch_depth;
    /* A stop requested inside the callback completes before the outermost dispatch returns. */
    if (f->dispatch_depth == 0 && f->stop_pending)
        do_stop(f);
}

/* ---- remote entity table ---- */

static msix_rt_result MSIX_RT_CALL remote_enumerate(void* self, msix_rt_archetype_info* items, uint32_t capacity,
                                                    uint32_t stride, uint32_t* count) {
    fixture* f = (fixture*)self;
    if (!on_thread(f))
        return MSIX_RT_E_WRONG_THREAD;
    if (count == NULL)
        return MSIX_RT_E_INVALID_ARGUMENT;
    if (items == NULL) {
        *count = 1;
        return MSIX_RT_OK;
    }
    if (stride < sizeof(msix_rt_archetype_info))
        return MSIX_RT_E_STRUCT_SIZE;
    if (capacity < 1) {
        *count = 0;
        return MSIX_RT_INCOMPLETE;
    }
    memset(items, 0, stride);
    /* struct_size reports what the callee filled: min(stride, its own size) (spec §4.2). */
    items->struct_size = (uint32_t)(stride < sizeof *items ? stride : sizeof *items);
    items->id = sv(k_archetype);
    *count = 1;
    return MSIX_RT_OK;
}

static msix_rt_result MSIX_RT_CALL remote_create(void* self, const msix_rt_entity_create_info* info,
                                                 msix_rt_entity_handle* out) {
    fixture* f = (fixture*)self;
    uint32_t i;
    if (out != NULL) { /* failure state first: the null handle (spec §9) */
        out->world = 0;
        out->slot = 0;
    }
    if (!on_thread(f))
        return MSIX_RT_E_WRONG_THREAD;
    if (info == NULL || out == NULL)
        return MSIX_RT_E_INVALID_ARGUMENT;
    if (info->struct_size < sizeof(msix_rt_entity_create_info))
        return MSIX_RT_E_STRUCT_SIZE;
    if (!f->started)
        return MSIX_RT_E_WRONG_STATE;
    if (f->world == 0)
        return MSIX_RT_E_WORLD_UNAVAILABLE;
    if (info->role != MSIX_RT_ROLE_REMOTE || !sv_equals(info->archetype, k_archetype))
        return MSIX_RT_E_UNSUPPORTED;
    if (!pose_valid(&info->pose))
        return MSIX_RT_E_INVALID_ARGUMENT;
    for (i = 0; i < FIXTURE_CAPACITY; ++i) {
        if (f->slots[i].slot == 0) {
            f->slots[i].slot = ++f->next_slot; /* never reused during the instance */
            f->slots[i].pose = info->pose;
            out->world = f->world;
            out->slot = f->slots[i].slot;
            return MSIX_RT_OK;
        }
    }
    return MSIX_RT_E_CAPACITY;
}

static msix_rt_result MSIX_RT_CALL remote_present(void* self, const msix_rt_entity_state* states, uint32_t count,
                                                  uint32_t stride, uint32_t* out_skipped) {
    fixture* f = (fixture*)self;
    uint32_t i, skipped = 0;
    if (out_skipped != NULL)
        *out_skipped = 0;
    if (!on_thread(f))
        return MSIX_RT_E_WRONG_THREAD;
    if (count > 0 && states == NULL)
        return MSIX_RT_E_INVALID_ARGUMENT;
    if (count > 0 && stride < sizeof(msix_rt_entity_state))
        return MSIX_RT_E_STRUCT_SIZE;
    if (!f->started)
        return MSIX_RT_E_WRONG_STATE;
    if (f->world == 0)
        return MSIX_RT_E_WORLD_UNAVAILABLE; /* failure state: zero count (spec §9) */
    for (i = 0; i < count; ++i) {
        const msix_rt_entity_state* s = (const msix_rt_entity_state*)((const char*)states + (size_t)i * stride);
        fixture_slot* slot = s->struct_size == stride ? find_live(f, s->handle) : NULL;
        if (slot == NULL || !pose_valid(&s->pose)) {
            ++skipped;
            continue;
        }
        slot->pose = s->pose;
    }
    if (out_skipped != NULL)
        *out_skipped = skipped;
    return MSIX_RT_OK;
}

static msix_rt_result MSIX_RT_CALL remote_retire(void* self, msix_rt_entity_handle handle) {
    fixture* f = (fixture*)self;
    fixture_slot* slot;
    if (!on_thread(f))
        return MSIX_RT_E_WRONG_THREAD;
    slot = find_live(f, handle);
    if (slot == NULL)
        return MSIX_RT_E_STALE_HANDLE;
    memset(slot, 0, sizeof *slot);
    return MSIX_RT_OK;
}

static uint32_t MSIX_RT_CALL remote_live_count(void* self) {
    fixture* f = (fixture*)self;
    uint32_t i, n = 0;
    if (!on_thread(f))
        return 0;
    for (i = 0; i < FIXTURE_CAPACITY; ++i)
        n += f->slots[i].slot != 0;
    return n;
}

/* ---- provider root ---- */

static msix_rt_result MSIX_RT_CALL provider_describe(void* self, msix_rt_provider_info* out) {
    fixture* f = (fixture*)self;
    if (out == NULL)
        return MSIX_RT_E_INVALID_ARGUMENT;
    if (out->struct_size < sizeof(msix_rt_provider_info))
        return MSIX_RT_E_STRUCT_SIZE;
    out->struct_size = (uint32_t)sizeof *out; /* min(caller, own): the caller's is larger here */
    out->abi_version = MSIX_RT_ABI_VERSION;
    out->name = sv("msix.check.c-provider");
    out->version = sv("0.1.0");
    out->application = sv("abi-check");
    out->build_evidence = sv("test fixture");
    out->presentation_thread_id = f->thread_id;
    out->flags = 0;
    out->max_entities = FIXTURE_CAPACITY;
    out->reserved0 = 0;
    return MSIX_RT_OK;
}

static msix_rt_result MSIX_RT_CALL provider_query(void* self, msix_rt_string_view id, uint32_t version,
                                                  const void** out_table) {
    fixture* f = (fixture*)self;
    if (out_table == NULL)
        return MSIX_RT_E_INVALID_ARGUMENT;
    *out_table = NULL;
    if (!on_thread(f))
        return MSIX_RT_E_WRONG_THREAD;
    if (sv_equals(id, MSIX_RT_CAP_ENTITY_REMOTE) && version <= f->remote.version) {
        *out_table = &f->remote;
        return MSIX_RT_OK;
    }
    return MSIX_RT_E_UNSUPPORTED;
}

static msix_rt_result MSIX_RT_CALL provider_start(void* self, const msix_rt_consumer* consumer) {
    fixture* f = (fixture*)self;
    if (!on_thread(f))
        return MSIX_RT_E_WRONG_THREAD;
    if (consumer == NULL)
        return MSIX_RT_E_INVALID_ARGUMENT;
    if (consumer->struct_size < sizeof(msix_rt_consumer))
        return MSIX_RT_E_STRUCT_SIZE;
    if (f->started)
        return MSIX_RT_E_WRONG_STATE;
    if (consumer->on_host_event == NULL || consumer->on_frame == NULL)
        return MSIX_RT_E_INVALID_ARGUMENT; /* required callbacks (spec §6.2) */
    f->consumer = consumer;
    f->started = 1;
    return MSIX_RT_OK;
}

static void do_stop(fixture* f) {
    f->stop_pending = 0;
    if (!f->started)
        return;
    forget_all(f); /* the fixture's "host objects" are released here; it has no sinks */
    f->consumer = NULL;
    f->started = 0;
}

static void MSIX_RT_CALL provider_stop(void* self) {
    fixture* f = (fixture*)self;
    if (!on_thread(f) || !f->started)
        return;
    if (f->dispatch_depth > 0) {
        f->stop_pending = 1; /* deferred: completes when the outermost dispatch returns */
        return;
    }
    do_stop(f);
}

static void MSIX_RT_CALL provider_close(void* self) {
    fixture* f = (fixture*)self;
    if (!on_thread(f))
        return;
    provider_stop(self);
    f->open = 0;
}

static uint64_t MSIX_RT_CALL provider_now_us(void* self) {
    LARGE_INTEGER counter, frequency;
    (void)self;
    QueryPerformanceCounter(&counter);
    QueryPerformanceFrequency(&frequency);
    return (uint64_t)(counter.QuadPart / frequency.QuadPart) * 1000000u +
           (uint64_t)(counter.QuadPart % frequency.QuadPart) * 1000000u / (uint64_t)frequency.QuadPart;
}

static uint64_t MSIX_RT_CALL provider_current_world(void* self) {
    fixture* f = (fixture*)self;
    return on_thread(f) ? f->world : 0;
}

static void MSIX_RT_CALL provider_request_frame(void* self) { (void)self; }

static uint32_t MSIX_RT_CALL provider_is_presentation_thread(void* self) { return (uint32_t)on_thread((fixture*)self); }

/* ---- exports ---- */

MSIX_RT_PROVIDER_EXPORT msix_rt_result MSIX_RT_CALL msix_rt_provider_open(const msix_rt_open_info* info,
                                                                          msix_rt_open_result* result) {
    fixture* f = &g_fixture;
    if (result == NULL)
        return MSIX_RT_E_INVALID_ARGUMENT;
    if (result->struct_size < sizeof(msix_rt_open_result))
        return MSIX_RT_E_STRUCT_SIZE; /* nothing may be written into a result that small */
    result->abi_version = MSIX_RT_ABI_VERSION;
    result->provider = NULL;
    if (info == NULL)
        return MSIX_RT_E_INVALID_ARGUMENT;
    if (info->struct_size < sizeof(msix_rt_open_info))
        return MSIX_RT_E_STRUCT_SIZE;
    if (info->abi_version_min > info->abi_version_max)
        return MSIX_RT_E_INVALID_ARGUMENT;
    /* 0.x rule (spec §3.2): the provider's exact version must lie in the consumer's range. */
    if (MSIX_RT_ABI_VERSION < info->abi_version_min || MSIX_RT_ABI_VERSION > info->abi_version_max)
        return MSIX_RT_E_VERSION_MISMATCH;
    if (f->open)
        return MSIX_RT_E_CAPACITY;

    memset(f, 0, sizeof *f);
    f->open = 1;
    f->thread_id = GetCurrentThreadId();
    f->world = 1; /* a world is ready from the start */
    f->last_world = 1;

    f->remote.struct_size = (uint32_t)sizeof f->remote;
    f->remote.version = MSIX_RT_CAP_ENTITY_REMOTE_VERSION;
    f->remote.self = f;
    f->remote.enumerate_archetypes = remote_enumerate;
    f->remote.create = remote_create;
    f->remote.present = remote_present;
    f->remote.retire = remote_retire;
    f->remote.live_count = remote_live_count;

    f->root.struct_size = (uint32_t)sizeof f->root;
    f->root.abi_version = MSIX_RT_ABI_VERSION;
    f->root.self = f;
    f->root.describe = provider_describe;
    f->root.query_capability = provider_query;
    f->root.start = provider_start;
    f->root.stop = provider_stop;
    f->root.close = provider_close;
    f->root.now_us = provider_now_us;
    f->root.current_world = provider_current_world;
    f->root.request_frame = provider_request_frame;
    f->root.is_presentation_thread = provider_is_presentation_thread;

    result->provider = &f->root;
    return MSIX_RT_OK;
}

/* Test-only export (not part of the ABI): simulates a host world reload. Handles are
 * forgotten before WORLD_LOST is delivered (spec §6.3), then a fresh generation is
 * announced. */
MSIX_RT_PROVIDER_EXPORT void MSIX_RT_CALL msix_rt_check_reload_world(void) {
    fixture* f = &g_fixture;
    uint64_t expired = f->world;
    forget_all(f);
    f->world = 0;
    notify(f, MSIX_RT_EVENT_WORLD_LOST, expired);
    f->world = ++f->last_world;
    notify(f, MSIX_RT_EVENT_WORLD_READY, f->world);
}

/* Compile-time proof that the export matches the entry point type (an initialiser of the
 * ABI function pointer type; any mismatch is a compile error with every compiler). */
msix_rt_provider_open_fn msix_rt_check_entry_type(void);
msix_rt_provider_open_fn msix_rt_check_entry_type(void) { return msix_rt_provider_open; }
