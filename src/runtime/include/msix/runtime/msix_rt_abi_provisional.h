/*
 * MSix runtime compatibility layer: PROVISIONAL capabilities of ABI 0.1.
 *
 * These tables have no consumer yet (ABI_SPECIFICATION.md §3.4, open question O-1). They
 * follow every rule of msix_rt_abi.h, but they may change in any 0.x release, and they
 * are kept apart from it so that the stable surface stays small:
 *   msix.local.entities  - enumerate application-owned entities (observe-only handles)
 *   msix.mechanics       - application actions and events (gameplay mechanics)
 *   msix.assets          - custom content registration
 */
#ifndef MSIX_RT_ABI_PROVISIONAL_H
#define MSIX_RT_ABI_PROVISIONAL_H

#include "msix/runtime/msix_rt_abi.h"

#pragma pack(push, 8)

MSIX_RT_EXTERN_C_BEGIN

#define MSIX_RT_CAP_LOCAL_ENTITIES "msix.local.entities"
#define MSIX_RT_CAP_LOCAL_ENTITIES_VERSION 1u
#define MSIX_RT_CAP_MECHANICS "msix.mechanics"
#define MSIX_RT_CAP_MECHANICS_VERSION 1u
#define MSIX_RT_CAP_ASSETS "msix.assets"
#define MSIX_RT_CAP_ASSETS_VERSION 1u

/* ==== P1. msix.local.entities (spec §7.2, provisional) ================================= */

typedef struct msix_rt_local_query {
    uint32_t struct_size;
    uint32_t flags;        /* reserved, 0 */
    double max_distance_m; /* from the local participant; <= 0 means provider default */
} msix_rt_local_query;

typedef struct msix_rt_local_entity {
    uint32_t struct_size;
    uint32_t flags;               /* MSIX_RT_OBSERVATION_* */
    msix_rt_entity_handle handle; /* observe-only (E_NOT_OWNED); same never-reused slot space
                                     as consumer-created handles, so they cannot collide */
    msix_rt_string_view archetype;
    uint64_t capture_time_us;
    msix_rt_pose pose;
    msix_rt_vec3f linear_velocity;
    float reserved0;
} msix_rt_local_entity;

typedef struct msix_rt_local_entities_api {
    uint32_t struct_size;
    uint32_t version;
    void* self;
    /* [presentation] Two-call enumeration (spec §7.6). `stride` = sizeof the caller's item. */
    msix_rt_result(MSIX_RT_CALL* enumerate)(void* self, const msix_rt_local_query* query,
                                            msix_rt_local_entity* items, uint32_t capacity, uint32_t stride,
                                            uint32_t* count) MSIX_RT_NOEXCEPT;
} msix_rt_local_entities_api;

/* ==== P2. Values (spec §7.5) ========================================================== */

#define MSIX_RT_VALUE_NULL 0u
#define MSIX_RT_VALUE_BOOL 1u /* as.i: 0 or 1 */
#define MSIX_RT_VALUE_INT64 2u
#define MSIX_RT_VALUE_FLOAT64 3u
#define MSIX_RT_VALUE_STRING 4u
#define MSIX_RT_VALUE_VEC3 5u
#define MSIX_RT_VALUE_ENTITY 6u

/* Frozen. Strings inside are borrowed (spec §7.5). */
typedef struct msix_rt_value {
    uint32_t type; /* MSIX_RT_VALUE_* */
    uint32_t reserved0;
    union {
        int64_t i;
        double f;
        msix_rt_string_view s;
        msix_rt_vec3d v;
        msix_rt_entity_handle e;
    } as;
} msix_rt_value;

MSIX_RT_STATIC_ASSERT(sizeof(msix_rt_value) == 32, "msix_rt_value layout");

/* ==== P3. msix.mechanics (spec §11, provisional) ====================================== */

typedef struct msix_rt_mechanic_info {
    uint32_t struct_size;
    uint32_t flags;                /* reserved, 0 */
    msix_rt_string_view name;      /* e.g. "vehicle.enter"; valid until close */
    msix_rt_string_view signature; /* comma-separated MSIX_RT_VALUE names, e.g. "entity,int64" */
} msix_rt_mechanic_info;

typedef struct msix_rt_app_event {
    uint32_t struct_size;
    uint32_t reserved0;
    msix_rt_string_view name;
    msix_rt_entity_handle subject; /* may be the null handle */
    const msix_rt_value* args;     /* borrowed for the call */
    uint32_t arg_count;
    uint32_t reserved1;
    uint64_t time_us;
} msix_rt_app_event;

typedef struct msix_rt_mechanics_sink {
    uint32_t struct_size;
    uint32_t reserved0;
    void* self;
    /* [presentation] An application event declared by enumerate_events. */
    void(MSIX_RT_CALL* on_app_event)(void* self, const msix_rt_app_event* event) MSIX_RT_NOEXCEPT;
} msix_rt_mechanics_sink;

typedef struct msix_rt_mechanics_api {
    uint32_t struct_size;
    uint32_t version;
    void* self;
    /* [presentation] Two-call enumeration of actions the consumer may invoke. */
    msix_rt_result(MSIX_RT_CALL* enumerate_actions)(void* self, msix_rt_mechanic_info* items, uint32_t capacity,
                                                    uint32_t stride, uint32_t* count) MSIX_RT_NOEXCEPT;
    /* [presentation] Two-call enumeration of events the application raises. */
    msix_rt_result(MSIX_RT_CALL* enumerate_events)(void* self, msix_rt_mechanic_info* items, uint32_t capacity,
                                                   uint32_t stride, uint32_t* count) MSIX_RT_NOEXCEPT;
    /* [presentation] Strings in *out_result stay valid until the next call to this table. */
    msix_rt_result(MSIX_RT_CALL* invoke)(void* self, msix_rt_string_view action, msix_rt_entity_handle target,
                                         const msix_rt_value* args, uint32_t arg_count,
                                         msix_rt_value* out_result) MSIX_RT_NOEXCEPT;
    /* [presentation] Same replacement rules as msix_rt_input_events_api.set_sink. */
    msix_rt_result(MSIX_RT_CALL* set_sink)(void* self, const msix_rt_mechanics_sink* sink) MSIX_RT_NOEXCEPT;
} msix_rt_mechanics_api;

/* ==== P4. msix.assets (spec §11, provisional) ========================================= */

#define MSIX_RT_ASSET_MODEL 1u
#define MSIX_RT_ASSET_TEXTURE 2u
#define MSIX_RT_ASSET_AUDIO 3u
#define MSIX_RT_ASSET_ANIMATION 4u
#define MSIX_RT_ASSET_APPLICATION 255u /* application-specific format */

#define MSIX_RT_ASSET_PENDING 1u
#define MSIX_RT_ASSET_READY 2u
#define MSIX_RT_ASSET_FAILED 3u

#define MSIX_RT_ASSETS_SURVIVE_WORLD_RELOAD 0x1u

typedef struct msix_rt_asset_desc {
    uint32_t struct_size;
    uint32_t type;              /* MSIX_RT_ASSET_* */
    msix_rt_string_view format; /* e.g. "gltf-binary" */
    msix_rt_string_view name;   /* consumer's logical name, diagnostics */
    uint8_t sha256[32];         /* digest of the content; the provider verifies it */
    const void* data;           /* content, borrowed for the call; or NULL and use path */
    uint64_t data_size;
    msix_rt_string_view path; /* absolute UTF-8 path; consumer keeps the file until READY/FAILED */
} msix_rt_asset_desc;

typedef struct msix_rt_assets_api {
    uint32_t struct_size;
    uint32_t version;
    void* self;
    uint32_t flags; /* MSIX_RT_ASSETS_* */
    uint32_t reserved0;
    /* [presentation] OK if (type, format) can be registered, else E_UNSUPPORTED. */
    msix_rt_result(MSIX_RT_CALL* supports)(void* self, uint32_t type, msix_rt_string_view format) MSIX_RT_NOEXCEPT;
    /* [presentation] *out_asset: non-zero id, never reused during the instance. */
    msix_rt_result(MSIX_RT_CALL* register_asset)(void* self, const msix_rt_asset_desc* desc,
                                                 uint64_t* out_asset) MSIX_RT_NOEXCEPT;
    /* [presentation] *out_state: MSIX_RT_ASSET_*. E_NOT_FOUND for unknown or unregistered ids. */
    msix_rt_result(MSIX_RT_CALL* asset_state)(void* self, uint64_t asset, uint32_t* out_state) MSIX_RT_NOEXCEPT;
    /* [presentation] Entities using the asset keep working until retired. */
    msix_rt_result(MSIX_RT_CALL* unregister_asset)(void* self, uint64_t asset) MSIX_RT_NOEXCEPT;
} msix_rt_assets_api;

MSIX_RT_EXTERN_C_END

#pragma pack(pop)

#endif /* MSIX_RT_ABI_PROVISIONAL_H */
