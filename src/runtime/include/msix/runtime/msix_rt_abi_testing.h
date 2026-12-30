/*
 * MSix runtime ABI 0.1: TEST-ONLY capability "msix.test.control".
 *
 * The conformance suite (tests/runtime/conformance) needs the host to perform actions that
 * a consumer can never request in production: reload the world, destroy an entity on the
 * host's own initiative, run frames, flood input, simulate device loss. A provider exposes
 * this table only in test builds of its host. A release build of a real host MUST NOT offer
 * it: it lets the consumer drive the host's world lifecycle.
 *
 * Every rule of msix_rt_abi.h applies (struct_size, noexcept, no exceptions, thread tags).
 * Unless tagged otherwise, functions are [presentation] and return E_WRONG_THREAD off it.
 * Actions run synchronously; resulting consumer callbacks are delivered before the
 * function returns, except where the action is defined to happen inside a later consumer
 * call (lose_world_during_next_call).
 */
#ifndef MSIX_RT_ABI_TESTING_H
#define MSIX_RT_ABI_TESTING_H

#include "msix/runtime/msix_rt_abi.h"

#pragma pack(push, 8)

MSIX_RT_EXTERN_C_BEGIN

#define MSIX_RT_CAP_TEST_CONTROL "msix.test.control"
#define MSIX_RT_CAP_TEST_CONTROL_VERSION 1u

/* Provider-side counters the suite checks. All counts are since open. */
typedef struct msix_rt_test_stats {
    uint32_t struct_size;
    uint32_t reserved0;
    uint64_t callbacks_delivered;      /* consumer + sink callbacks */
    uint64_t callbacks_after_stop;     /* must be 0 (spec §6.4) */
    uint64_t nested_deliveries;        /* callbacks inside a consumer call; must be 0 (spec §5.4) */
    uint64_t live_entities;            /* consumer-created entities still held, in ANY world (orphans count) */
    uint64_t pending_creations;        /* created but not yet materialised */
    uint64_t input_dropped;            /* input events dropped by the bounded queue */
    uint64_t sinks_registered;         /* currently registered sinks (render + input + other) */
    uint64_t provider_threads_running; /* threads the provider owns that are still running */
} msix_rt_test_stats;

typedef struct msix_rt_test_control_api {
    uint32_t struct_size;
    uint32_t version;
    void* self;
    /* Runs n host frames (each delivers queued events, then on_frame). */
    msix_rt_result(MSIX_RT_CALL* pump_frames)(void* self, uint32_t n) MSIX_RT_NOEXCEPT;
    /* WORLD_LOST of the current world, then WORLD_READY of a new one. */
    msix_rt_result(MSIX_RT_CALL* reload_world)(void* self) MSIX_RT_NOEXCEPT;
    msix_rt_result(MSIX_RT_CALL* unload_world)(void* self) MSIX_RT_NOEXCEPT;
    msix_rt_result(MSIX_RT_CALL* load_world)(void* self) MSIX_RT_NOEXCEPT;
    /* The host destroys a consumer-created entity: on_entity_lost(handle, reason). */
    msix_rt_result(MSIX_RT_CALL* destroy_entity)(void* self, msix_rt_entity_handle handle,
                                                 msix_rt_result reason) MSIX_RT_NOEXCEPT;
    /* 0 = create materialises synchronously; n > 0 = asynchronous with at most n pending,
     * after which create returns E_QUEUE_FULL. */
    msix_rt_result(MSIX_RT_CALL* set_async_creation)(void* self, uint32_t max_pending) MSIX_RT_NOEXCEPT;
    /* Materialises every pending creation. If fail_next_creation was set, the first one
     * fails and is reported through on_entity_lost with that reason. */
    msix_rt_result(MSIX_RT_CALL* complete_creations)(void* self) MSIX_RT_NOEXCEPT;
    msix_rt_result(MSIX_RT_CALL* fail_next_creation)(void* self, msix_rt_result reason) MSIX_RT_NOEXCEPT;
    /* The next consumer call into any capability makes the world unload from inside that
     * call; the provider must queue WORLD_LOST and deliver it only after the call returns
     * (at the next frame), and the call fails with E_WORLD_UNAVAILABLE. */
    msix_rt_result(MSIX_RT_CALL* lose_world_during_next_call)(void* self) MSIX_RT_NOEXCEPT;
    msix_rt_result(MSIX_RT_CALL* set_paused)(void* self, uint32_t paused) MSIX_RT_NOEXCEPT;
    /* [any] Queues input events as if they came from the OS (bounded, coalescing queue). */
    msix_rt_result(MSIX_RT_CALL* post_input)(void* self, const msix_rt_input_event* events, uint32_t count,
                                             uint32_t stride) MSIX_RT_NOEXCEPT;
    /* Delivers queued input on the input thread and waits until it is delivered. */
    msix_rt_result(MSIX_RT_CALL* pump_input)(void* self) MSIX_RT_NOEXCEPT;
    /* Renders n frames on the render thread (overlay pass) and waits. E_UNSUPPORTED if the
     * provider has no render capability. */
    msix_rt_result(MSIX_RT_CALL* render_frames)(void* self, uint32_t n) MSIX_RT_NOEXCEPT;
    /* Simulates device loss and re-creation: DEVICE_LOST then DEVICE_CREATED. */
    msix_rt_result(MSIX_RT_CALL* simulate_device_loss)(void* self) MSIX_RT_NOEXCEPT;
    /* [any] Counters. */
    msix_rt_result(MSIX_RT_CALL* stats)(void* self, msix_rt_test_stats* out) MSIX_RT_NOEXCEPT;
    /* The capability `id` stops working: CAPABILITY_LOST, then its functions return E_WRONG_STATE. */
    msix_rt_result(MSIX_RT_CALL* lose_capability)(void* self, msix_rt_string_view id) MSIX_RT_NOEXCEPT;
    /* The host asks to exit: EXIT_REQUESTED. */
    msix_rt_result(MSIX_RT_CALL* request_exit)(void* self) MSIX_RT_NOEXCEPT;
    /* Host-initiated teardown without the consumer (spec §6.4): the effects of stop, nothing
     * delivered afterwards. */
    msix_rt_result(MSIX_RT_CALL* force_stop)(void* self) MSIX_RT_NOEXCEPT;
} msix_rt_test_control_api;

MSIX_RT_EXTERN_C_END

#pragma pack(pop)

#endif /* MSIX_RT_ABI_TESTING_H */
