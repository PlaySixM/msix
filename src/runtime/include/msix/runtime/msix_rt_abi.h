/*
 * MSix runtime compatibility layer: C ABI between a host-application PROVIDER and a
 * multiplayer client CONSUMER.  ABI version 0.1 (provisional).
 *
 * This header is normative for names and layout. docs/runtime/ABI_SPECIFICATION.md is
 * normative for behaviour (lifecycle, threading, ownership, errors). Section numbers in
 * comments ("spec §N") refer to that document.
 *
 *   provider  - implemented by the host application or its supported plugin/mod SDK;
 *               owns application objects, threads and the window.
 *   consumer  - the multiplayer client (e.g. a SixM adapter); owns replication, replica
 *               state and interpolation.
 *
 * Provisional capabilities without a consumer yet (local entity enumeration, mechanics,
 * assets) are in msix_rt_abi_provisional.h.
 *
 * Thread tags used below (spec §2):
 *   [presentation] only on the provider's presentation thread
 *   [render]       only on the thread named by the capability (render_thread_id)
 *   [input]        only on the thread named by the capability (input_thread_id)
 *   [any]          any thread; the implementation is thread-safe and non-blocking
 *
 * Requirements: C99 or C++11 or later; Windows x64. Depends only on <stddef.h> and
 * <stdint.h>. No allocation, exception, CRT object or C++ type crosses this boundary.
 */
#ifndef MSIX_RT_ABI_H
#define MSIX_RT_ABI_H

#include <stddef.h>
#include <stdint.h>

#if !defined(_WIN64)
#error "msix_rt_abi.h 0.1 supports Windows x64 only"
#endif

/* ---- Language glue ----------------------------------------------------------------- */

#if defined(__cplusplus)
#define MSIX_RT_EXTERN_C extern "C"
#define MSIX_RT_EXTERN_C_BEGIN extern "C" {
#define MSIX_RT_EXTERN_C_END }
#else
#define MSIX_RT_EXTERN_C
#define MSIX_RT_EXTERN_C_BEGIN
#define MSIX_RT_EXTERN_C_END
#endif

/* Function pointer types are noexcept in C++17 and later, so a C++ implementation that
 * may throw does not convert to them (spec §9). MSVC reports the language level in
 * _MSVC_LANG unless /Zc:__cplusplus is set. */
#if defined(__cplusplus) && ((defined(_MSVC_LANG) && _MSVC_LANG >= 201703L) || __cplusplus >= 201703L)
#define MSIX_RT_NOEXCEPT noexcept
#else
#define MSIX_RT_NOEXCEPT
#endif

/* x64 has a single calling convention; the keyword documents intent and is harmless. */
#define MSIX_RT_CALL __cdecl

/* For the one exported entry point of a provider module (spec §3.1). */
#define MSIX_RT_PROVIDER_EXPORT MSIX_RT_EXTERN_C __declspec(dllexport)

#if defined(__cplusplus)
#define MSIX_RT_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
#define MSIX_RT_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#else
/* Pre-C11: a negative array size fails to compile; a typedef is a valid file-scope
 * declaration, so the trailing semicolon is not a stray empty declaration. */
#define MSIX_RT_CONCAT_(a, b) a##b
#define MSIX_RT_CONCAT(a, b) MSIX_RT_CONCAT_(a, b)
#define MSIX_RT_STATIC_ASSERT(cond, msg) \
    typedef char MSIX_RT_CONCAT(msix_rt_static_assert_, __LINE__)[(cond) ? 1 : -1]
#endif

/* Layout is fixed regardless of the includer's packing (spec §4). */
#pragma pack(push, 8)

MSIX_RT_EXTERN_C_BEGIN

/* ---- Versions (spec §3.2) ----------------------------------------------------------- */

#define MSIX_RT_MAKE_VERSION(major, minor) ((((uint32_t)(major)) << 16) | (((uint32_t)(minor)) & 0xFFFFu))
#define MSIX_RT_VERSION_MAJOR(version) (((uint32_t)(version)) >> 16)
#define MSIX_RT_VERSION_MINOR(version) (((uint32_t)(version)) & 0xFFFFu)

#define MSIX_RT_ABI_VERSION_MAJOR 0
#define MSIX_RT_ABI_VERSION_MINOR 1
#define MSIX_RT_ABI_VERSION MSIX_RT_MAKE_VERSION(MSIX_RT_ABI_VERSION_MAJOR, MSIX_RT_ABI_VERSION_MINOR)

/* ---- Results (spec §9) -------------------------------------------------------------- */

typedef int32_t msix_rt_result;

#define MSIX_RT_OK 0
#define MSIX_RT_INCOMPLETE 1 /* two-call enumeration: more items than capacity */

#define MSIX_RT_E_INVALID_ARGUMENT (-1)
#define MSIX_RT_E_VERSION_MISMATCH (-2)
#define MSIX_RT_E_STRUCT_SIZE (-3)
#define MSIX_RT_E_UNSUPPORTED (-4)
#define MSIX_RT_E_WRONG_THREAD (-5)
#define MSIX_RT_E_WRONG_STATE (-6)
#define MSIX_RT_E_WORLD_UNAVAILABLE (-7)
#define MSIX_RT_E_STALE_HANDLE (-8)
#define MSIX_RT_E_NOT_OWNED (-9)
#define MSIX_RT_E_CAPACITY (-10)
#define MSIX_RT_E_QUEUE_FULL (-11)
#define MSIX_RT_E_NOT_FOUND (-12)
#define MSIX_RT_E_OUT_OF_MEMORY (-13)
#define MSIX_RT_E_DEVICE_LOST (-14)
#define MSIX_RT_E_INTERNAL (-15)

/* Unknown codes from a newer peer: negative = failure, non-negative = success. */
#define MSIX_RT_SUCCEEDED(result) ((result) >= 0)
#define MSIX_RT_FAILED(result) ((result) < 0)

/* ---- Struct versioning helpers (spec §4.2) ------------------------------------------ */

/* True when the struct (or table) pointed to by `ptr` is large enough to contain `member`. */
#define MSIX_RT_HAS_MEMBER(ptr, type, member) \
    ((size_t)(ptr)->struct_size >= offsetof(type, member) + sizeof(((type*)0)->member))
/* True when a table contains `fn` and it is non-null (an optional function). */
#define MSIX_RT_HAS_FUNCTION(table, type, fn) (MSIX_RT_HAS_MEMBER(table, type, fn) && (table)->fn != NULL)

/* ---- Frozen value types (spec §4.3): never extended, no struct_size ----------------- */

/* UTF-8 text, not necessarily NUL-terminated. {NULL, 0} is the empty string. */
typedef struct msix_rt_string_view {
    const char* data;
    size_t size;
} msix_rt_string_view;

typedef struct msix_rt_vec3d {
    double x, y, z;
} msix_rt_vec3d;

typedef struct msix_rt_vec3f {
    float x, y, z;
} msix_rt_vec3f;

/* Unit quaternion, x/y/z/w order. */
typedef struct msix_rt_quatf {
    float x, y, z, w;
} msix_rt_quatf;

/* Canonical frame (spec §8): metres, right-handed, +Z up, +Y forward. */
typedef struct msix_rt_pose {
    msix_rt_vec3d position;
    msix_rt_quatf orientation;
} msix_rt_pose;

/* Generation-scoped entity identifier (spec §7.3). world == 0 is the null handle.
 * A (world, slot) pair is never reused during one provider instance. */
typedef struct msix_rt_entity_handle {
    uint64_t world;
    uint64_t slot;
} msix_rt_entity_handle;

MSIX_RT_STATIC_ASSERT(sizeof(void*) == 8, "msix_rt ABI requires 64-bit pointers");
MSIX_RT_STATIC_ASSERT(sizeof(msix_rt_string_view) == 16, "msix_rt_string_view layout");
MSIX_RT_STATIC_ASSERT(sizeof(msix_rt_vec3d) == 24, "msix_rt_vec3d layout");
MSIX_RT_STATIC_ASSERT(sizeof(msix_rt_vec3f) == 12, "msix_rt_vec3f layout");
MSIX_RT_STATIC_ASSERT(sizeof(msix_rt_quatf) == 16, "msix_rt_quatf layout");
MSIX_RT_STATIC_ASSERT(sizeof(msix_rt_pose) == 40, "msix_rt_pose layout");
MSIX_RT_STATIC_ASSERT(sizeof(msix_rt_entity_handle) == 16, "msix_rt_entity_handle layout");

/* ---- Constants ---------------------------------------------------------------------- */

/* Host events (msix_rt_host_event.type, spec §6.2). */
#define MSIX_RT_EVENT_WORLD_LOST 1u      /* world = expired generation */
#define MSIX_RT_EVENT_WORLD_READY 2u     /* world = new generation */
#define MSIX_RT_EVENT_PAUSED 3u
#define MSIX_RT_EVENT_RESUMED 4u
#define MSIX_RT_EVENT_FOCUS_LOST 5u
#define MSIX_RT_EVENT_FOCUS_GAINED 6u
#define MSIX_RT_EVENT_EXIT_REQUESTED 7u
#define MSIX_RT_EVENT_CAPABILITY_LOST 8u /* capability = id of the table that stopped working */

/* Log levels (msix_rt_consumer.on_log). */
#define MSIX_RT_LOG_DEBUG 0u
#define MSIX_RT_LOG_INFO 1u
#define MSIX_RT_LOG_WARNING 2u
#define MSIX_RT_LOG_ERROR 3u

/* msix_rt_provider_info.flags */
#define MSIX_RT_PROVIDER_FRAMES_WHILE_PAUSED 0x1u /* on_frame continues while paused (spec §5.3) */
#define MSIX_RT_PROVIDER_MODULE_PINNED 0x2u       /* module stays loaded until process exit */

/* msix_rt_frame_info.flags */
#define MSIX_RT_FRAME_PAUSED 0x1u
#define MSIX_RT_FRAME_REQUESTED 0x2u /* this frame was produced by request_frame */

/* ---- Capability ids and versions (spec §3.4) ---------------------------------------- */

#define MSIX_RT_CAP_LOCAL_OBSERVE "msix.local.observe"
#define MSIX_RT_CAP_LOCAL_OBSERVE_VERSION 1u
#define MSIX_RT_CAP_INPUT_INTENT "msix.input.intent"
#define MSIX_RT_CAP_INPUT_INTENT_VERSION 1u
#define MSIX_RT_CAP_ENTITY_REMOTE "msix.entity.remote"
#define MSIX_RT_CAP_ENTITY_REMOTE_VERSION 1u
#define MSIX_RT_CAP_INPUT_EVENTS "msix.input.events"
#define MSIX_RT_CAP_INPUT_EVENTS_VERSION 1u
#define MSIX_RT_CAP_RENDER_D3D11 "msix.render.d3d11"
#define MSIX_RT_CAP_RENDER_D3D11_VERSION 1u
#define MSIX_RT_CAP_RENDER_D3D12 "msix.render.d3d12" /* reserved: no table in 0.1 */

/* ---- Forward declarations ----------------------------------------------------------- */

struct msix_rt_provider;
struct msix_rt_consumer;

/* ==== 1. Entry and negotiation (spec §3) ============================================== */

typedef struct msix_rt_open_info {
    uint32_t struct_size;
    uint32_t abi_version_min;          /* lowest ABI version the consumer accepts */
    uint32_t abi_version_max;          /* highest ABI version the consumer accepts */
    uint32_t flags;                    /* reserved, 0 */
    msix_rt_string_view consumer_name; /* diagnostics; borrowed for the call */
} msix_rt_open_info;

typedef struct msix_rt_open_result {
    uint32_t struct_size;
    uint32_t abi_version; /* out: provider's selected (or, on mismatch, own) ABI version */
    const struct msix_rt_provider* provider; /* out: valid until provider->close; NULL on failure */
} msix_rt_open_result;

/* The only symbol a provider module exports. Not thread-safe with respect to itself.
 * Returns OK, E_VERSION_MISMATCH, E_STRUCT_SIZE, E_INVALID_ARGUMENT, E_CAPACITY,
 * E_OUT_OF_MEMORY or E_INTERNAL. */
typedef msix_rt_result(MSIX_RT_CALL* msix_rt_provider_open_fn)(const msix_rt_open_info* info,
                                                               msix_rt_open_result* result) MSIX_RT_NOEXCEPT;
#define MSIX_RT_PROVIDER_OPEN_SYMBOL "msix_rt_provider_open"

/* ==== 2. Provider root (spec §3.3, §6) ================================================= */

typedef struct msix_rt_provider_info {
    uint32_t struct_size;
    uint32_t abi_version;
    msix_rt_string_view name;           /* provider id, reverse-domain, e.g. "msix.synthapp" */
    msix_rt_string_view version;        /* provider build version */
    msix_rt_string_view application;    /* host application identity */
    msix_rt_string_view build_evidence; /* build id or hash for evidence records */
    uint32_t presentation_thread_id;    /* Win32 thread id */
    uint32_t flags;                     /* MSIX_RT_PROVIDER_* */
    uint32_t max_entities;              /* consumer-created entities alive at once; 0 = unknown */
    uint32_t reserved0;
} msix_rt_provider_info;

typedef struct msix_rt_provider {
    uint32_t struct_size;
    uint32_t abi_version;
    void* self;

    /* [any] Strings stay valid until close. */
    msix_rt_result(MSIX_RT_CALL* describe)(void* self, msix_rt_provider_info* out) MSIX_RT_NOEXCEPT;
    /* [presentation] Before or after start. *out_table points to a capability table whose
     * version is >= `version`; valid until close. E_UNSUPPORTED if absent or too old. */
    msix_rt_result(MSIX_RT_CALL* query_capability)(void* self, msix_rt_string_view id, uint32_t version,
                                                   const void** out_table) MSIX_RT_NOEXCEPT;
    /* [presentation] `consumer` must stay valid until stop has taken effect. E_WRONG_STATE
     * if started; E_INVALID_ARGUMENT if a required callback (on_host_event, on_frame) is NULL. */
    msix_rt_result(MSIX_RT_CALL* start)(void* self, const struct msix_rt_consumer* consumer) MSIX_RT_NOEXCEPT;
    /* [presentation] Idempotent. Releases consumer entities, input capture and cursor
     * override, removes every sink (render, input, mechanics) and fences their threads.
     * Called from inside a consumer callback, it is deferred and completes, fences
     * included, before the provider returns from its outermost callback dispatch. No
     * consumer or sink callback (on_log included) runs after stop has taken effect. */
    void(MSIX_RT_CALL* stop)(void* self) MSIX_RT_NOEXCEPT;
    /* [presentation] Stops if needed, joins provider threads, destroys the instance. Never
     * from inside a callback. After close, no pointer obtained from this provider is valid. */
    void(MSIX_RT_CALL* close)(void* self) MSIX_RT_NOEXCEPT;
    /* [any] Monotonic microseconds; the clock domain of every *_time_us value. */
    uint64_t(MSIX_RT_CALL* now_us)(void* self) MSIX_RT_NOEXCEPT;
    /* [presentation] Current world generation; 0 = no world (also when called off-thread). */
    uint64_t(MSIX_RT_CALL* current_world)(void* self) MSIX_RT_NOEXCEPT;
    /* [any] Asks for an on_frame soon (coalesced). Lets a network thread wake a paused host. */
    void(MSIX_RT_CALL* request_frame)(void* self) MSIX_RT_NOEXCEPT;
    /* [any] Non-zero when called on the presentation thread. */
    uint32_t(MSIX_RT_CALL* is_presentation_thread)(void* self) MSIX_RT_NOEXCEPT;
} msix_rt_provider;

/* ==== 3. Consumer callbacks (spec §6.2) =============================================== */

typedef struct msix_rt_host_event {
    uint32_t struct_size;
    uint32_t type;                  /* MSIX_RT_EVENT_* */
    uint64_t world;                 /* see MSIX_RT_EVENT_*; otherwise the current generation */
    msix_rt_string_view capability; /* CAPABILITY_LOST only; borrowed for the call */
} msix_rt_host_event;

typedef struct msix_rt_frame_info {
    uint32_t struct_size;
    uint32_t flags; /* MSIX_RT_FRAME_* */
    uint64_t frame_index;
    uint64_t now_us;
    uint64_t world;
    uint64_t delta_us; /* simulation time since the previous frame */
} msix_rt_frame_info;

/* The provider never calls the consumer, or any sink, from inside a call the consumer is
 * making into the provider; transitions detected then are delivered after it returns
 * (spec §5.4). */
typedef struct msix_rt_consumer {
    uint32_t struct_size;
    uint32_t reserved0;
    void* self;
    /* [presentation] Required. World and application transitions, in order, never dropped. */
    void(MSIX_RT_CALL* on_host_event)(void* self, const msix_rt_host_event* event) MSIX_RT_NOEXCEPT;
    /* [presentation] Required. Once per host frame at a stable sync point; the place to do
     * per-frame work. */
    void(MSIX_RT_CALL* on_frame)(void* self, const msix_rt_frame_info* frame) MSIX_RT_NOEXCEPT;
    /* [presentation] Optional (may be NULL). A consumer-created entity was destroyed by the
     * host or failed to materialise. The handle is already stale when this runs. */
    void(MSIX_RT_CALL* on_entity_lost)(void* self, msix_rt_entity_handle handle,
                                       msix_rt_result reason) MSIX_RT_NOEXCEPT;
    /* [any] Optional (may be NULL). Diagnostics. Must be thread-safe and must not block. */
    void(MSIX_RT_CALL* on_log)(void* self, uint32_t level, msix_rt_string_view message) MSIX_RT_NOEXCEPT;
} msix_rt_consumer;

/* ==== 4. msix.local.observe (spec §7.1) =============================================== */

#define MSIX_RT_OBSERVATION_HAS_VELOCITY 0x1u

typedef struct msix_rt_local_observation {
    uint32_t struct_size;
    uint32_t flags;           /* MSIX_RT_OBSERVATION_* */
    uint64_t world;           /* generation the sample was captured in */
    uint64_t capture_time_us; /* actual capture time, provider clock */
    msix_rt_pose pose;
    msix_rt_vec3f linear_velocity; /* m/s, if HAS_VELOCITY */
    float reserved0;
} msix_rt_local_observation;

typedef struct msix_rt_local_observe_api {
    uint32_t struct_size;
    uint32_t version;
    void* self;
    /* [presentation] OK, E_WORLD_UNAVAILABLE, E_NOT_FOUND (no local participant), E_WRONG_STATE. */
    msix_rt_result(MSIX_RT_CALL* observe_local)(void* self, msix_rt_local_observation* out) MSIX_RT_NOEXCEPT;
} msix_rt_local_observe_api;

/* ==== 5. msix.input.intent (spec §7.4) ================================================ */

#define MSIX_RT_INTENT_NO_FOCUS 0x1u    /* application has no input focus; move is zero */
#define MSIX_RT_INTENT_HAS_HEADING 0x2u

typedef struct msix_rt_intent {
    uint32_t struct_size;
    uint32_t flags; /* MSIX_RT_INTENT_* */
    uint64_t world;
    uint64_t sample_time_us;
    msix_rt_vec3f move; /* canonical frame direction, length <= 1 */
    float heading_deg;  /* degrees clockwise from +Y, (-180, 180], if HAS_HEADING */
} msix_rt_intent;

typedef struct msix_rt_input_intent_api {
    uint32_t struct_size;
    uint32_t version;
    void* self;
    /* [presentation] OK, E_WORLD_UNAVAILABLE, E_WRONG_STATE. */
    msix_rt_result(MSIX_RT_CALL* sample_intent)(void* self, msix_rt_intent* out) MSIX_RT_NOEXCEPT;
} msix_rt_input_intent_api;

/* ==== 6. msix.entity.remote (spec §7.3) =============================================== */

#define MSIX_RT_ROLE_REMOTE 0u
#define MSIX_RT_ROLE_LOCAL_ECHO 1u /* reserved: semantics open (SixM Q-S3) */

/* Hints for the application's own render smoothing; the provider never extrapolates
 * beyond the presented state (interpolation belongs to the consumer, spec §7.3). */
#define MSIX_RT_STATE_TELEPORT 0x1u     /* do not smooth from the previous pose */
#define MSIX_RT_STATE_HAS_VELOCITY 0x2u /* linear_velocity is valid (e.g. motion blur, audio) */

typedef struct msix_rt_archetype_info {
    uint32_t struct_size;
    uint32_t flags;         /* reserved, 0 */
    msix_rt_string_view id; /* e.g. "sixm.marker"; valid until close */
} msix_rt_archetype_info;

typedef struct msix_rt_entity_create_info {
    uint32_t struct_size;
    uint32_t role;                 /* MSIX_RT_ROLE_* */
    msix_rt_string_view archetype; /* borrowed for the call */
    uint64_t consumer_key;         /* opaque to the provider (diagnostics only) */
    uint64_t asset;                /* msix.assets id, or 0 */
    msix_rt_pose pose;
} msix_rt_entity_create_info;

typedef struct msix_rt_entity_state {
    uint32_t struct_size;
    uint32_t flags; /* MSIX_RT_STATE_* */
    msix_rt_entity_handle handle;
    msix_rt_pose pose;
    msix_rt_vec3f linear_velocity;
    float reserved0;
} msix_rt_entity_state;

typedef struct msix_rt_entity_remote_api {
    uint32_t struct_size;
    uint32_t version;
    void* self;
    /* [presentation] Two-call enumeration of supported archetypes. */
    msix_rt_result(MSIX_RT_CALL* enumerate_archetypes)(void* self, msix_rt_archetype_info* items,
                                                       uint32_t capacity, uint32_t stride,
                                                       uint32_t* count) MSIX_RT_NOEXCEPT;
    /* [presentation] Synchronous. OK, E_WORLD_UNAVAILABLE, E_UNSUPPORTED (archetype or role),
     * E_NOT_FOUND (unknown asset id), E_CAPACITY, E_QUEUE_FULL, E_INVALID_ARGUMENT,
     * E_STRUCT_SIZE, E_WRONG_STATE. */
    msix_rt_result(MSIX_RT_CALL* create)(void* self, const msix_rt_entity_create_info* info,
                                         msix_rt_entity_handle* out) MSIX_RT_NOEXCEPT;
    /* [presentation] Applies already-interpolated states. Stale, foreign or invalid entries
     * are skipped and counted in *out_skipped (may be NULL). */
    msix_rt_result(MSIX_RT_CALL* present)(void* self, const msix_rt_entity_state* states, uint32_t count,
                                          uint32_t stride, uint32_t* out_skipped) MSIX_RT_NOEXCEPT;
    /* [presentation] OK, or E_STALE_HANDLE / E_NOT_OWNED with no side effect (also when not
     * started: stop released everything); E_WRONG_THREAD. */
    msix_rt_result(MSIX_RT_CALL* retire)(void* self, msix_rt_entity_handle handle) MSIX_RT_NOEXCEPT;
    /* [presentation] Consumer-created entities currently alive (conformance and diagnostics). */
    uint32_t(MSIX_RT_CALL* live_count)(void* self) MSIX_RT_NOEXCEPT;
} msix_rt_entity_remote_api;

/* ==== 7. msix.input.events (spec §10, provisional; see UI_COORDINATION.md) ============ */

#define MSIX_RT_INPUT_MOUSE_MOVE 1u
#define MSIX_RT_INPUT_MOUSE_DOWN 2u
#define MSIX_RT_INPUT_MOUSE_UP 3u
#define MSIX_RT_INPUT_MOUSE_WHEEL 4u
#define MSIX_RT_INPUT_MOUSE_HWHEEL 5u
#define MSIX_RT_INPUT_MOUSE_LEAVE 6u
#define MSIX_RT_INPUT_KEY_DOWN 7u
#define MSIX_RT_INPUT_KEY_UP 8u
#define MSIX_RT_INPUT_TEXT 9u
#define MSIX_RT_INPUT_IME_COMPOSITION 10u /* reserved: not delivered in 0.1 */

/* Same values as msix::ui::MouseButton. */
#define MSIX_RT_BUTTON_NONE 0u
#define MSIX_RT_BUTTON_LEFT 1u
#define MSIX_RT_BUTTON_RIGHT 2u
#define MSIX_RT_BUTTON_MIDDLE 3u
#define MSIX_RT_BUTTON_X1 4u
#define MSIX_RT_BUTTON_X2 5u

/* Same bit values as msix::ui::Modifier. */
#define MSIX_RT_MOD_SHIFT 0x01u
#define MSIX_RT_MOD_CTRL 0x02u
#define MSIX_RT_MOD_ALT 0x04u
#define MSIX_RT_MOD_META 0x08u
#define MSIX_RT_MOD_LEFT_BUTTON 0x10u
#define MSIX_RT_MOD_RIGHT_BUTTON 0x20u
#define MSIX_RT_MOD_MIDDLE_BUTTON 0x40u

#define MSIX_RT_INPUT_FLAG_REPEAT 0x1u

#define MSIX_RT_INPUT_PASS 0u
#define MSIX_RT_INPUT_CONSUMED 1u

/* Input classes for set_capture. */
#define MSIX_RT_CAPTURE_KEYBOARD 0x1u
#define MSIX_RT_CAPTURE_MOUSE 0x2u
#define MSIX_RT_CAPTURE_TEXT 0x4u
#define MSIX_RT_CAPTURE_GAMEPAD 0x8u

typedef struct msix_rt_input_event {
    uint32_t struct_size;
    uint32_t kind; /* MSIX_RT_INPUT_* */
    uint64_t time_us;
    uint32_t modifiers; /* MSIX_RT_MOD_* */
    uint32_t button;    /* MSIX_RT_BUTTON_*, for DOWN/UP */
    int32_t x;          /* physical pixels relative to the render target's top-left */
    int32_t y;
    int32_t wheel_delta;  /* WHEEL_DELTA units (120 per notch) */
    uint32_t virtual_key; /* Windows virtual-key code, KEY_DOWN/KEY_UP */
    uint32_t scan_code;
    uint32_t flags;           /* MSIX_RT_INPUT_FLAG_* */
    msix_rt_string_view text; /* TEXT: committed UTF-8; borrowed for the call */
    uint64_t dropped_before;  /* events the provider dropped since the previous delivery */
} msix_rt_input_event;

typedef struct msix_rt_input_sink {
    uint32_t struct_size;
    uint32_t reserved0;
    void* self;
    /* [input] Returns MSIX_RT_INPUT_PASS or MSIX_RT_INPUT_CONSUMED (advisory). */
    uint32_t(MSIX_RT_CALL* on_input)(void* self, const msix_rt_input_event* event) MSIX_RT_NOEXCEPT;
} msix_rt_input_sink;

typedef struct msix_rt_input_events_api {
    uint32_t struct_size;
    uint32_t version;
    void* self;
    uint32_t input_thread_id; /* thread on which on_input runs */
    uint32_t reserved0;
    /* [presentation] Replaces the sink; NULL removes it and returns OK in every state.
     * Returns after any on_input already running has returned. The sink must stay valid
     * until it is replaced or removed, or stop has taken effect. */
    msix_rt_result(MSIX_RT_CALL* set_sink)(void* self, const msix_rt_input_sink* sink) MSIX_RT_NOEXCEPT;
    /* [presentation] Withholds these MSIX_RT_CAPTURE_* classes from the application. */
    msix_rt_result(MSIX_RT_CALL* set_capture)(void* self, uint32_t classes) MSIX_RT_NOEXCEPT;
    /* [presentation] Non-zero shows the system cursor over the render target. */
    msix_rt_result(MSIX_RT_CALL* set_cursor_visible)(void* self, uint32_t visible) MSIX_RT_NOEXCEPT;
} msix_rt_input_events_api;

/* ==== 8. msix.render.d3d11 (spec §10, provisional; see UI_COORDINATION.md) ============ */

#define MSIX_RT_DEVICE_CREATED 1u  /* new device (first, or after loss); device != NULL */
#define MSIX_RT_DEVICE_LOST 2u     /* release every object created on the old device now */
#define MSIX_RT_DEVICE_RESIZED 3u  /* render target size or format changed */
#define MSIX_RT_DEVICE_DETACHED 4u /* last call to this sink (replaced, removed or stop):
                                      release everything; device still valid */

typedef struct msix_rt_d3d11_frame {
    uint32_t struct_size;
    uint32_t flags;      /* reserved, 0 */
    void* device;        /* ID3D11Device*, borrowed for the call */
    void* context;       /* ID3D11DeviceContext* (immediate), borrowed for the call */
    void* render_target; /* ID3D11RenderTargetView*, bound, borrowed for the call */
    uint32_t width;
    uint32_t height;
    uint32_t dxgi_format; /* DXGI_FORMAT of the render target */
    uint32_t reserved0;
    uint64_t frame_index; /* matches msix_rt_frame_info.frame_index of the simulated frame */
} msix_rt_d3d11_frame;

typedef struct msix_rt_render_d3d11_sink {
    uint32_t struct_size;
    uint32_t reserved0;
    void* self;
    /* [render] `device` is an ID3D11Device* borrowed for the call (NULL for LOST). Never
     * blocks on the presentation thread (set_sink waits for it). */
    void(MSIX_RT_CALL* on_device_event)(void* self, uint32_t event, void* device, uint32_t width,
                                        uint32_t height, uint32_t dxgi_format) MSIX_RT_NOEXCEPT;
    /* [render] Overlay pass after the application's scene, before present. */
    void(MSIX_RT_CALL* on_overlay)(void* self, const msix_rt_d3d11_frame* frame) MSIX_RT_NOEXCEPT;
} msix_rt_render_d3d11_sink;

typedef struct msix_rt_render_d3d11_api {
    uint32_t struct_size;
    uint32_t version;
    void* self;
    uint32_t render_thread_id; /* thread on which the sink is called */
    uint32_t reserved0;
    /* [presentation] Replaces the sink; NULL removes it and returns OK in every state. If a
     * device exists, the old sink receives DEVICE_DETACHED on the render thread, and only
     * then does set_sink return (a fence). The new sink receives DEVICE_CREATED before its
     * first on_overlay. */
    msix_rt_result(MSIX_RT_CALL* set_sink)(void* self, const msix_rt_render_d3d11_sink* sink) MSIX_RT_NOEXCEPT;
} msix_rt_render_d3d11_api;

MSIX_RT_EXTERN_C_END

#pragma pack(pop)

#endif /* MSIX_RT_ABI_H */
