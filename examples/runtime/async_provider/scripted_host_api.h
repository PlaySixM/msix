/*
 * Example-only capability of the async example provider: lets its tests read the simulated
 * host's ground truth and drive its knobs. Follows the ABI table rules (struct_size, version,
 * noexcept, fixed-width types). Not part of the runtime ABI.
 */
#ifndef MSIX_RT_EXAMPLE_SCRIPTED_HOST_API_H
#define MSIX_RT_EXAMPLE_SCRIPTED_HOST_API_H

#include "msix/runtime/msix_rt_abi.h"

#pragma pack(push, 8)

MSIX_RT_EXTERN_C_BEGIN

#define MSIX_RT_EXAMPLE_CAP_SCRIPTED_HOST "msix.example.scripted_host"
#define MSIX_RT_EXAMPLE_CAP_SCRIPTED_HOST_VERSION 1u

typedef struct msix_rt_example_host_counters {
    uint32_t struct_size;
    uint32_t reserved0;
    /* the simulated application */
    uint64_t objects_alive;
    uint64_t tasks_running;
    uint64_t tasks_held;          /* tasks the host still holds (running or awaiting release) */
    uint64_t release_violations;  /* release of a running or unknown task: must stay 0 */
    uint64_t completed, failed, destroyed;
    uint64_t begin_create_calls, destroy_calls;
    /* the lifecycle in front of it */
    uint64_t lc_queued, lc_in_flight, lc_live, lc_settling, lc_retiring;
    uint64_t lc_materialized, lc_lost_timed_out, lc_lost_host_failed, lc_lost_host_refused, lc_lost_vanished;
    uint64_t lc_late_completions, lc_destroyed, lc_retire_failed, lc_cancelled_before_dispatch;
    uint64_t lc_duplicate_keys_refused, lc_unretirable;
} msix_rt_example_host_counters;

typedef struct msix_rt_example_scripted_host_api {
    uint32_t struct_size;
    uint32_t version;
    void* self;
    /* [presentation] */
    msix_rt_result(MSIX_RT_CALL* counters)(void* self, msix_rt_example_host_counters* out) MSIX_RT_NOEXCEPT;
    /* The next creation completes after `ticks` frames (UINT32_MAX: never). */
    msix_rt_result(MSIX_RT_CALL* set_next_latency)(void* self, uint32_t ticks) MSIX_RT_NOEXCEPT;
    /* The next creation fails with `reason` (negative). */
    msix_rt_result(MSIX_RT_CALL* fail_next_create)(void* self, msix_rt_result reason) MSIX_RT_NOEXCEPT;
    /* Destroyed objects disappear after `ticks` frames (UINT32_MAX: never). */
    msix_rt_result(MSIX_RT_CALL* set_destroy_defer)(void* self, uint32_t ticks) MSIX_RT_NOEXCEPT;
    /* The next n destroy calls are refused by the host. */
    msix_rt_result(MSIX_RT_CALL* set_destroy_fail_next)(void* self, uint32_t n) MSIX_RT_NOEXCEPT;
    /* The host removes an object on its own; E_NOT_FOUND if there is none at that reference. */
    msix_rt_result(MSIX_RT_CALL* vanish)(void* self, uint64_t object_ref) MSIX_RT_NOEXCEPT;
    /* Reference (slot) of the lowest live object, for vanish() and object_position(); E_NOT_FOUND if none. */
    msix_rt_result(MSIX_RT_CALL* first_object)(void* self, uint64_t* out_ref) MSIX_RT_NOEXCEPT;
    /* The simulated object's current position (application units = canonical here); E_NOT_FOUND if none. */
    msix_rt_result(MSIX_RT_CALL* object_position)(void* self, uint64_t object_ref, msix_rt_vec3d* out) MSIX_RT_NOEXCEPT;
} msix_rt_example_scripted_host_api;

MSIX_RT_EXTERN_C_END

#pragma pack(pop)

#endif /* MSIX_RT_EXAMPLE_SCRIPTED_HOST_API_H */
