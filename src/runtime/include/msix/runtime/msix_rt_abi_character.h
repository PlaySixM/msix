/*
 * MSix runtime ABI 0.1: PROVISIONAL character and world-place capabilities (C002 phase 5).
 *
 *   msix.character       character archetypes, provider-described appearance parameters
 *                        (body, face morphs, hair, colours, clothing components, accessories),
 *                        validation, application and read-back
 *   msix.world.places    abstract place identifiers (interiors, properties, instance templates),
 *                        availability, loading, and transitions of the local participant
 *
 * Design rule: the PROVIDER DESCRIBES what its application supports; the consumer never
 * assumes that every application has the same character system. Every request that names
 * something the provider does not support is answered explicitly, item by item
 * (msix_rt_appearance_issue), never silently ignored. Behaviour: ABI_SPECIFICATION.md §16;
 * contract notes: docs/runtime/CHARACTER_WORLD_CONTRACTS.md.
 *
 * Provisional: may change in any 0.x release. No server-side appearance or property schema
 * existed when this was written; the ids here are the provider's own and a server schema maps
 * onto them (see the contract notes).
 */
#ifndef MSIX_RT_ABI_CHARACTER_H
#define MSIX_RT_ABI_CHARACTER_H

#include "msix/runtime/msix_rt_abi_provisional.h" /* msix_rt_value */

#pragma pack(push, 8)

MSIX_RT_EXTERN_C_BEGIN

#define MSIX_RT_CAP_CHARACTER "msix.character"
#define MSIX_RT_CAP_CHARACTER_VERSION 1u
#define MSIX_RT_CAP_PLACES "msix.world.places"
#define MSIX_RT_CAP_PLACES_VERSION 1u

/* ==== C1. Character archetypes and appearance parameters ============================== */

/* msix_rt_character_archetype_info.features: what this archetype's appearance can express. */
#define MSIX_RT_CHAR_BODY_SHAPE 0x01u  /* body proportions (scalars) */
#define MSIX_RT_CHAR_FACE_MORPHS 0x02u /* facial morph targets */
#define MSIX_RT_CHAR_HAIR 0x04u
#define MSIX_RT_CHAR_COLORS 0x08u      /* skin, eye, hair colours */
#define MSIX_RT_CHAR_CLOTHING 0x10u    /* clothing component slots */
#define MSIX_RT_CHAR_ACCESSORIES 0x20u /* accessory slots (may be empty) */
#define MSIX_RT_CHAR_RUNTIME_CHANGE 0x40u /* appearance may change after creation */
#define MSIX_RT_CHAR_LOCAL_READBACK 0x80u /* the local participant's appearance can be read */

typedef struct msix_rt_character_archetype_info {
    uint32_t struct_size;
    uint32_t features;      /* MSIX_RT_CHAR_* */
    msix_rt_string_view id; /* an archetype also listed by msix.entity.remote; valid until close */
    uint32_t parameter_count;
    uint32_t reserved0;
} msix_rt_character_archetype_info;

/* Parameter kinds. Value type expected by apply/validate in brackets. */
#define MSIX_RT_PARAM_SCALAR 1u    /* continuous, [FLOAT64] within [min, max] */
#define MSIX_RT_PARAM_MORPH 2u     /* facial/body morph weight, [FLOAT64] within [min, max] */
#define MSIX_RT_PARAM_INTEGER 3u   /* [INT64] within [min, max] */
#define MSIX_RT_PARAM_COLOR 4u     /* linear RGB, [VEC3] each in [0, 1] */
#define MSIX_RT_PARAM_OPTION 5u    /* one of enumerated options, [STRING] option id */
#define MSIX_RT_PARAM_COMPONENT 6u /* clothing slot: [STRING] option id (an asset) */
#define MSIX_RT_PARAM_ACCESSORY 7u /* accessory slot: [STRING] option id, or [NULL] for none */

/* msix_rt_appearance_param_info.flags */
#define MSIX_RT_PARAM_REQUIRED 0x1u       /* must be given at creation (default otherwise) */
#define MSIX_RT_PARAM_RUNTIME_MUTABLE 0x2u /* may change after creation */

typedef struct msix_rt_appearance_param_info {
    uint32_t struct_size;
    uint32_t kind;             /* MSIX_RT_PARAM_* */
    msix_rt_string_view id;    /* stable provider id, e.g. "face.jaw_width", "clothing.torso" */
    msix_rt_string_view group; /* "body", "face", "hair", "color", "clothing", "accessory", ... */
    double min;                /* SCALAR, MORPH, INTEGER */
    double max;
    double default_value;      /* SCALAR, MORPH, INTEGER */
    uint32_t flags;            /* MSIX_RT_PARAM_* flags */
    uint32_t option_count;     /* OPTION, COMPONENT, ACCESSORY */
} msix_rt_appearance_param_info;

/* An option of an OPTION, COMPONENT or ACCESSORY parameter. */
typedef struct msix_rt_appearance_option_info {
    uint32_t struct_size;
    uint32_t flags;             /* reserved, 0 */
    msix_rt_string_view id;     /* stable option id (an application asset identifier) */
    uint64_t asset;             /* msix.assets id if this option is custom content, else 0 */
} msix_rt_appearance_option_info;

/* One requested parameter value. */
typedef struct msix_rt_appearance_value {
    msix_rt_string_view param; /* parameter id */
    msix_rt_value value;       /* typed as the parameter's kind requires */
} msix_rt_appearance_value;

/* Per-value outcome of validate/apply. */
#define MSIX_RT_ISSUE_UNKNOWN_PARAM 1u   /* the archetype has no such parameter */
#define MSIX_RT_ISSUE_WRONG_TYPE 2u      /* value type does not match the parameter kind */
#define MSIX_RT_ISSUE_OUT_OF_RANGE 3u    /* outside [min, max] or colour outside [0, 1] */
#define MSIX_RT_ISSUE_UNKNOWN_OPTION 4u  /* option id not offered */
#define MSIX_RT_ISSUE_NOT_MUTABLE 5u     /* cannot change after creation */
#define MSIX_RT_ISSUE_DUPLICATE 6u       /* the same parameter twice in one request */
#define MSIX_RT_ISSUE_UNSUPPORTED 7u     /* known kind the provider cannot apply right now */

typedef struct msix_rt_appearance_issue {
    uint32_t struct_size;
    uint32_t code;  /* MSIX_RT_ISSUE_* */
    uint32_t index; /* index into the request's values */
    uint32_t reserved0;
} msix_rt_appearance_issue;

/* apply_appearance flags */
#define MSIX_RT_APPLY_ATOMIC 0x1u /* apply nothing if any value has an issue (default: apply the valid ones) */

typedef struct msix_rt_character_api {
    uint32_t struct_size;
    uint32_t version;
    void* self;
    /* [presentation] Two-call enumeration of archetypes that have an appearance. */
    msix_rt_result(MSIX_RT_CALL* enumerate_archetypes)(void* self, msix_rt_character_archetype_info* items,
                                                       uint32_t capacity, uint32_t stride,
                                                       uint32_t* count) MSIX_RT_NOEXCEPT;
    /* [presentation] Two-call enumeration of an archetype's parameters. E_NOT_FOUND for an
     * archetype without appearance. Strings valid until close. */
    msix_rt_result(MSIX_RT_CALL* enumerate_parameters)(void* self, msix_rt_string_view archetype,
                                                       msix_rt_appearance_param_info* items, uint32_t capacity,
                                                       uint32_t stride, uint32_t* count) MSIX_RT_NOEXCEPT;
    /* [presentation] Two-call enumeration of a parameter's options. */
    msix_rt_result(MSIX_RT_CALL* enumerate_options)(void* self, msix_rt_string_view archetype,
                                                    msix_rt_string_view param,
                                                    msix_rt_appearance_option_info* items, uint32_t capacity,
                                                    uint32_t stride, uint32_t* count) MSIX_RT_NOEXCEPT;
    /* [presentation] Checks values against the archetype without applying them. OK when there
     * are no issues; E_INVALID_ARGUMENT with *issue_count issues otherwise (issues written up
     * to issue_capacity, two-call semantics for the count). */
    msix_rt_result(MSIX_RT_CALL* validate_appearance)(void* self, msix_rt_string_view archetype,
                                                      const msix_rt_appearance_value* values, uint32_t value_count,
                                                      msix_rt_appearance_issue* issues, uint32_t issue_capacity,
                                                      uint32_t issue_stride, uint32_t* issue_count) MSIX_RT_NOEXCEPT;
    /* [presentation] Applies values to a consumer-created entity of a character archetype.
     * E_STALE_HANDLE/E_NOT_OWNED as for retire; E_UNSUPPORTED if the archetype has no
     * appearance. With issues: ATOMIC applies nothing and returns E_INVALID_ARGUMENT;
     * otherwise the valid values are applied and the call returns OK with *issue_count > 0. */
    msix_rt_result(MSIX_RT_CALL* apply_appearance)(void* self, msix_rt_entity_handle entity, uint32_t flags,
                                                   const msix_rt_appearance_value* values, uint32_t value_count,
                                                   msix_rt_appearance_issue* issues, uint32_t issue_capacity,
                                                   uint32_t issue_stride, uint32_t* issue_count) MSIX_RT_NOEXCEPT;
    /* [presentation] Reads back the applied appearance of a consumer entity (two-call). String
     * values stay valid until the next call to this table. */
    msix_rt_result(MSIX_RT_CALL* get_appearance)(void* self, msix_rt_entity_handle entity,
                                                 msix_rt_appearance_value* values, uint32_t capacity,
                                                 uint32_t* count) MSIX_RT_NOEXCEPT;
    /* [presentation] The local participant's archetype and appearance (two-call), if the
     * archetype has MSIX_RT_CHAR_LOCAL_READBACK; else E_UNSUPPORTED. */
    msix_rt_result(MSIX_RT_CALL* get_local_appearance)(void* self, msix_rt_string_view* archetype,
                                                       msix_rt_appearance_value* values, uint32_t capacity,
                                                       uint32_t* count) MSIX_RT_NOEXCEPT;
} msix_rt_character_api;

/* ==== C2. Places: interiors, properties, instances, transitions ======================== */

#define MSIX_RT_PLACE_INTERIOR 1u          /* an enterable interior */
#define MSIX_RT_PLACE_PROPERTY 2u          /* an ownable property (ownership lives on the server) */
#define MSIX_RT_PLACE_INSTANCE_TEMPLATE 3u /* a place that can be instanced per group */
#define MSIX_RT_PLACE_REGION 4u            /* an exterior region */

/* msix_rt_place_info.flags */
#define MSIX_RT_PLACE_AVAILABLE 0x01u      /* exists in this application build */
#define MSIX_RT_PLACE_STREAMED 0x02u       /* must be loaded (request_load) before use */
#define MSIX_RT_PLACE_INSTANCEABLE 0x04u   /* several isolated copies can exist */
#define MSIX_RT_PLACE_ENTERABLE 0x08u      /* the local participant can transition into it */
#define MSIX_RT_PLACE_CHANGES_WORLD 0x10u  /* entering it is a world change (LOST/READY) */

typedef struct msix_rt_place_info {
    uint32_t struct_size;
    uint32_t kind;          /* MSIX_RT_PLACE_* kind */
    msix_rt_string_view id; /* stable abstract id, e.g. "interior.apartment.03"; valid until close */
    uint32_t flags;         /* MSIX_RT_PLACE_* flags */
    uint32_t capacity;      /* participants it supports; 0 = unknown */
    msix_rt_pose entrance;  /* canonical frame, in the exterior world (or origin if none) */
} msix_rt_place_info;

#define MSIX_RT_PLACE_STATE_UNAVAILABLE 0u
#define MSIX_RT_PLACE_STATE_AVAILABLE 1u /* known, not loaded */
#define MSIX_RT_PLACE_STATE_LOADING 2u
#define MSIX_RT_PLACE_STATE_LOADED 3u

/* Place events (msix_rt_place_event.type). */
#define MSIX_RT_PLACE_EVENT_LOADED 1u
#define MSIX_RT_PLACE_EVENT_LOAD_FAILED 2u
#define MSIX_RT_PLACE_EVENT_UNLOADED 3u
#define MSIX_RT_PLACE_EVENT_TRANSITION_STARTED 4u
#define MSIX_RT_PLACE_EVENT_TRANSITION_COMPLETED 5u
#define MSIX_RT_PLACE_EVENT_TRANSITION_FAILED 6u

typedef struct msix_rt_place_event {
    uint32_t struct_size;
    uint32_t type;           /* MSIX_RT_PLACE_EVENT_* */
    msix_rt_string_view place; /* borrowed for the call */
    uint64_t instance;       /* the consumer's instance key of the transition, else 0 */
    uint64_t request;        /* the id returned by request_load / transition */
    msix_rt_result reason;   /* failures */
    uint32_t reserved0;
} msix_rt_place_event;

typedef struct msix_rt_places_sink {
    uint32_t struct_size;
    uint32_t reserved0;
    void* self;
    /* [presentation] Same delivery rules as on_host_event (never nested, never dropped). */
    void(MSIX_RT_CALL* on_place_event)(void* self, const msix_rt_place_event* event) MSIX_RT_NOEXCEPT;
} msix_rt_places_sink;

typedef struct msix_rt_places_api {
    uint32_t struct_size;
    uint32_t version;
    void* self;
    /* [presentation] Two-call enumeration of places. */
    msix_rt_result(MSIX_RT_CALL* enumerate_places)(void* self, msix_rt_place_info* items, uint32_t capacity,
                                                   uint32_t stride, uint32_t* count) MSIX_RT_NOEXCEPT;
    /* [presentation] MSIX_RT_PLACE_STATE_*; E_NOT_FOUND for an unknown id. */
    msix_rt_result(MSIX_RT_CALL* place_state)(void* self, msix_rt_string_view place, uint32_t* out_state) MSIX_RT_NOEXCEPT;
    /* [presentation] Starts loading a STREAMED place; LOADED or LOAD_FAILED follows. */
    msix_rt_result(MSIX_RT_CALL* request_load)(void* self, msix_rt_string_view place, uint64_t* out_request) MSIX_RT_NOEXCEPT;
    /* [presentation] The consumer no longer needs the place loaded. */
    msix_rt_result(MSIX_RT_CALL* release)(void* self, msix_rt_string_view place) MSIX_RT_NOEXCEPT;
    /* [presentation] Moves the local participant into `place` (an ENTERABLE place; NULL/empty
     * = back to the exterior) as part of the consumer's instance `instance` (opaque, from the
     * server), arriving at `arrival` (canonical frame, relative to the place). TRANSITION_*
     * events follow; a CHANGES_WORLD place also produces WORLD_LOST/WORLD_READY. */
    msix_rt_result(MSIX_RT_CALL* transition)(void* self, msix_rt_string_view place, uint64_t instance,
                                             const msix_rt_pose* arrival, uint64_t* out_request) MSIX_RT_NOEXCEPT;
    /* [presentation] The place and instance the local participant is in ({NULL,0}/0 = exterior). */
    msix_rt_result(MSIX_RT_CALL* current_place)(void* self, msix_rt_string_view* place, uint64_t* instance) MSIX_RT_NOEXCEPT;
    /* [presentation] Same replacement and fence rules as the input set_sink. */
    msix_rt_result(MSIX_RT_CALL* set_sink)(void* self, const msix_rt_places_sink* sink) MSIX_RT_NOEXCEPT;
} msix_rt_places_api;

MSIX_RT_EXTERN_C_END

#pragma pack(pop)

#endif /* MSIX_RT_ABI_CHARACTER_H */
