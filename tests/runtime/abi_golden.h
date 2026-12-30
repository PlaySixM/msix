/*
 * Golden layout of msix_rt ABI 0.1. Included by C and C++ check translation units; every
 * entry is a compile-time assertion in both languages. A change here is an ABI change and
 * needs an ABI_SPECIFICATION.md change log entry (spec §4.4).
 */
#ifndef MSIX_RT_ABI_GOLDEN_H
#define MSIX_RT_ABI_GOLDEN_H

#include "msix/runtime/msix_rt_abi_provisional.h"
#include "msix/runtime/msix_rt_abi_character.h"
#include "msix/runtime/msix_rt_abi_testing.h"
#include "msix/runtime/msix_rt_bootstrap.h"
#include "msix/runtime/msix_ui_ipc.h"

#if defined(__cplusplus)
#define MSIX_RT_ALIGNOF(type) alignof(type)
#else
#define MSIX_RT_ALIGNOF(type) _Alignof(type)
#endif

#define GOLDEN_SIZE(type, size, align)                                                   \
    MSIX_RT_STATIC_ASSERT(sizeof(type) == (size), "golden size of " #type);              \
    MSIX_RT_STATIC_ASSERT(MSIX_RT_ALIGNOF(type) == (align), "golden alignment of " #type)
#define GOLDEN_OFFSET(type, member, offset) \
    MSIX_RT_STATIC_ASSERT(offsetof(type, member) == (offset), "golden offset of " #type "." #member)

/* Frozen value types. */
GOLDEN_SIZE(msix_rt_string_view, 16, 8);
GOLDEN_OFFSET(msix_rt_string_view, size, 8);
GOLDEN_SIZE(msix_rt_vec3d, 24, 8);
GOLDEN_SIZE(msix_rt_vec3f, 12, 4);
GOLDEN_SIZE(msix_rt_quatf, 16, 4);
GOLDEN_OFFSET(msix_rt_quatf, w, 12);
GOLDEN_SIZE(msix_rt_pose, 40, 8);
GOLDEN_OFFSET(msix_rt_pose, orientation, 24);
GOLDEN_SIZE(msix_rt_entity_handle, 16, 8);
GOLDEN_OFFSET(msix_rt_entity_handle, slot, 8);
GOLDEN_SIZE(msix_rt_value, 32, 8);
GOLDEN_OFFSET(msix_rt_value, as, 8);

/* Entry. */
GOLDEN_SIZE(msix_rt_open_info, 32, 8);
GOLDEN_OFFSET(msix_rt_open_info, abi_version_min, 4);
GOLDEN_OFFSET(msix_rt_open_info, abi_version_max, 8);
GOLDEN_OFFSET(msix_rt_open_info, consumer_name, 16);
GOLDEN_SIZE(msix_rt_open_result, 16, 8);
GOLDEN_OFFSET(msix_rt_open_result, abi_version, 4);
GOLDEN_OFFSET(msix_rt_open_result, provider, 8);

/* Provider root. */
GOLDEN_SIZE(msix_rt_provider_info, 88, 8);
GOLDEN_OFFSET(msix_rt_provider_info, name, 8);
GOLDEN_OFFSET(msix_rt_provider_info, build_evidence, 56);
GOLDEN_OFFSET(msix_rt_provider_info, presentation_thread_id, 72);
GOLDEN_OFFSET(msix_rt_provider_info, max_entities, 80);
GOLDEN_SIZE(msix_rt_provider, 88, 8);
GOLDEN_OFFSET(msix_rt_provider, self, 8);
GOLDEN_OFFSET(msix_rt_provider, describe, 16);
GOLDEN_OFFSET(msix_rt_provider, query_capability, 24);
GOLDEN_OFFSET(msix_rt_provider, start, 32);
GOLDEN_OFFSET(msix_rt_provider, stop, 40);
GOLDEN_OFFSET(msix_rt_provider, close, 48);
GOLDEN_OFFSET(msix_rt_provider, now_us, 56);
GOLDEN_OFFSET(msix_rt_provider, current_world, 64);
GOLDEN_OFFSET(msix_rt_provider, request_frame, 72);
GOLDEN_OFFSET(msix_rt_provider, is_presentation_thread, 80);

/* Consumer. */
GOLDEN_SIZE(msix_rt_host_event, 32, 8);
GOLDEN_OFFSET(msix_rt_host_event, world, 8);
GOLDEN_OFFSET(msix_rt_host_event, capability, 16);
GOLDEN_SIZE(msix_rt_frame_info, 40, 8);
GOLDEN_OFFSET(msix_rt_frame_info, frame_index, 8);
GOLDEN_OFFSET(msix_rt_frame_info, delta_us, 32);
GOLDEN_SIZE(msix_rt_consumer, 48, 8);
GOLDEN_OFFSET(msix_rt_consumer, on_host_event, 16);
GOLDEN_OFFSET(msix_rt_consumer, on_frame, 24);
GOLDEN_OFFSET(msix_rt_consumer, on_entity_lost, 32);
GOLDEN_OFFSET(msix_rt_consumer, on_log, 40);

/* Observation and intent. */
GOLDEN_SIZE(msix_rt_local_observation, 80, 8);
GOLDEN_OFFSET(msix_rt_local_observation, world, 8);
GOLDEN_OFFSET(msix_rt_local_observation, capture_time_us, 16);
GOLDEN_OFFSET(msix_rt_local_observation, pose, 24);
GOLDEN_OFFSET(msix_rt_local_observation, linear_velocity, 64);
GOLDEN_SIZE(msix_rt_local_observe_api, 24, 8);
GOLDEN_OFFSET(msix_rt_local_observe_api, observe_local, 16);
GOLDEN_SIZE(msix_rt_local_query, 16, 8);
GOLDEN_OFFSET(msix_rt_local_query, max_distance_m, 8);
GOLDEN_SIZE(msix_rt_local_entity, 104, 8);
GOLDEN_OFFSET(msix_rt_local_entity, handle, 8);
GOLDEN_OFFSET(msix_rt_local_entity, archetype, 24);
GOLDEN_OFFSET(msix_rt_local_entity, capture_time_us, 40);
GOLDEN_OFFSET(msix_rt_local_entity, pose, 48);
GOLDEN_OFFSET(msix_rt_local_entity, linear_velocity, 88);
GOLDEN_SIZE(msix_rt_local_entities_api, 24, 8);
GOLDEN_SIZE(msix_rt_intent, 40, 8);
GOLDEN_OFFSET(msix_rt_intent, sample_time_us, 16);
GOLDEN_OFFSET(msix_rt_intent, move, 24);
GOLDEN_OFFSET(msix_rt_intent, heading_deg, 36);
GOLDEN_SIZE(msix_rt_input_intent_api, 24, 8);

/* Remote entities. */
GOLDEN_SIZE(msix_rt_archetype_info, 24, 8);
GOLDEN_SIZE(msix_rt_entity_create_info, 80, 8);
GOLDEN_OFFSET(msix_rt_entity_create_info, role, 4);
GOLDEN_OFFSET(msix_rt_entity_create_info, archetype, 8);
GOLDEN_OFFSET(msix_rt_entity_create_info, consumer_key, 24);
GOLDEN_OFFSET(msix_rt_entity_create_info, asset, 32);
GOLDEN_OFFSET(msix_rt_entity_create_info, pose, 40);
GOLDEN_SIZE(msix_rt_entity_state, 80, 8);
GOLDEN_OFFSET(msix_rt_entity_state, handle, 8);
GOLDEN_OFFSET(msix_rt_entity_state, pose, 24);
GOLDEN_OFFSET(msix_rt_entity_state, linear_velocity, 64);
GOLDEN_SIZE(msix_rt_entity_remote_api, 56, 8);
GOLDEN_OFFSET(msix_rt_entity_remote_api, enumerate_archetypes, 16);
GOLDEN_OFFSET(msix_rt_entity_remote_api, create, 24);
GOLDEN_OFFSET(msix_rt_entity_remote_api, present, 32);
GOLDEN_OFFSET(msix_rt_entity_remote_api, retire, 40);
GOLDEN_OFFSET(msix_rt_entity_remote_api, live_count, 48);

/* Input events. */
GOLDEN_SIZE(msix_rt_input_event, 72, 8);
GOLDEN_OFFSET(msix_rt_input_event, time_us, 8);
GOLDEN_OFFSET(msix_rt_input_event, modifiers, 16);
GOLDEN_OFFSET(msix_rt_input_event, x, 24);
GOLDEN_OFFSET(msix_rt_input_event, wheel_delta, 32);
GOLDEN_OFFSET(msix_rt_input_event, scan_code, 40);
GOLDEN_OFFSET(msix_rt_input_event, text, 48);
GOLDEN_OFFSET(msix_rt_input_event, dropped_before, 64);
GOLDEN_SIZE(msix_rt_input_sink, 24, 8);
GOLDEN_SIZE(msix_rt_input_events_api, 48, 8);
GOLDEN_OFFSET(msix_rt_input_events_api, input_thread_id, 16);
GOLDEN_OFFSET(msix_rt_input_events_api, set_sink, 24);
GOLDEN_OFFSET(msix_rt_input_events_api, set_cursor_visible, 40);

/* Rendering. */
GOLDEN_SIZE(msix_rt_d3d11_frame, 56, 8);
GOLDEN_OFFSET(msix_rt_d3d11_frame, device, 8);
GOLDEN_OFFSET(msix_rt_d3d11_frame, render_target, 24);
GOLDEN_OFFSET(msix_rt_d3d11_frame, width, 32);
GOLDEN_OFFSET(msix_rt_d3d11_frame, frame_index, 48);
GOLDEN_SIZE(msix_rt_render_d3d11_sink, 32, 8);
GOLDEN_SIZE(msix_rt_render_d3d11_api, 32, 8);
GOLDEN_OFFSET(msix_rt_render_d3d11_api, render_thread_id, 16);
GOLDEN_OFFSET(msix_rt_render_d3d11_api, set_sink, 24);

/* Mechanics and assets. */
GOLDEN_SIZE(msix_rt_mechanic_info, 40, 8);
GOLDEN_SIZE(msix_rt_app_event, 64, 8);
GOLDEN_OFFSET(msix_rt_app_event, subject, 24);
GOLDEN_OFFSET(msix_rt_app_event, args, 40);
GOLDEN_OFFSET(msix_rt_app_event, time_us, 56);
GOLDEN_SIZE(msix_rt_mechanics_sink, 24, 8);
GOLDEN_SIZE(msix_rt_mechanics_api, 48, 8);
GOLDEN_SIZE(msix_rt_asset_desc, 104, 8);
GOLDEN_OFFSET(msix_rt_asset_desc, sha256, 40);
GOLDEN_OFFSET(msix_rt_asset_desc, data, 72);
GOLDEN_OFFSET(msix_rt_asset_desc, data_size, 80);
GOLDEN_OFFSET(msix_rt_asset_desc, path, 88);
GOLDEN_SIZE(msix_rt_assets_api, 56, 8);
GOLDEN_OFFSET(msix_rt_assets_api, supports, 24);
GOLDEN_OFFSET(msix_rt_assets_api, unregister_asset, 48);

/* C002: character and places (provisional), test control, T1 bootstrap. */
GOLDEN_SIZE(msix_rt_character_archetype_info, 32, 8);
GOLDEN_OFFSET(msix_rt_character_archetype_info, parameter_count, 24);
GOLDEN_SIZE(msix_rt_appearance_param_info, 72, 8);
GOLDEN_OFFSET(msix_rt_appearance_param_info, group, 24);
GOLDEN_OFFSET(msix_rt_appearance_param_info, min, 40);
GOLDEN_OFFSET(msix_rt_appearance_param_info, default_value, 56);
GOLDEN_OFFSET(msix_rt_appearance_param_info, option_count, 68);
GOLDEN_SIZE(msix_rt_appearance_option_info, 32, 8);
GOLDEN_OFFSET(msix_rt_appearance_option_info, asset, 24);
GOLDEN_SIZE(msix_rt_appearance_value, 48, 8);
GOLDEN_OFFSET(msix_rt_appearance_value, value, 16);
GOLDEN_SIZE(msix_rt_appearance_issue, 16, 4);
GOLDEN_OFFSET(msix_rt_appearance_issue, index, 8);
GOLDEN_SIZE(msix_rt_character_api, 72, 8);
GOLDEN_OFFSET(msix_rt_character_api, get_local_appearance, 64);
GOLDEN_SIZE(msix_rt_place_info, 72, 8);
GOLDEN_OFFSET(msix_rt_place_info, flags, 24);
GOLDEN_OFFSET(msix_rt_place_info, entrance, 32);
GOLDEN_SIZE(msix_rt_place_event, 48, 8);
GOLDEN_OFFSET(msix_rt_place_event, request, 32);
GOLDEN_OFFSET(msix_rt_place_event, reason, 40);
GOLDEN_SIZE(msix_rt_places_sink, 24, 8);
GOLDEN_SIZE(msix_rt_places_api, 72, 8);
GOLDEN_OFFSET(msix_rt_places_api, set_sink, 64);
GOLDEN_SIZE(msix_rt_test_stats, 72, 8);
GOLDEN_OFFSET(msix_rt_test_stats, provider_threads_running, 64);
GOLDEN_SIZE(msix_rt_test_control_api, 160, 8);
GOLDEN_OFFSET(msix_rt_test_control_api, force_stop, 152);
GOLDEN_OFFSET(msix_rt_test_control_api, stats, 128);
GOLDEN_SIZE(msix_rt_attach_info, 32, 8);
GOLDEN_OFFSET(msix_rt_attach_info, open, 8);
GOLDEN_OFFSET(msix_rt_attach_info, args, 16);

/* UI IPC protocol 1.0 (UI_IPC_PROTOCOL.md). */
GOLDEN_SIZE(msix_ui_ipc_header, 8, 4);
GOLDEN_SIZE(msix_ui_ipc_rect, 16, 4);
GOLDEN_SIZE(msix_ui_ipc_hello, 56, 4);
GOLDEN_OFFSET(msix_ui_ipc_hello, nonce, 8);
GOLDEN_OFFSET(msix_ui_ipc_hello, adapter_luid_low, 24);
GOLDEN_OFFSET(msix_ui_ipc_hello, requested_caps, 48);
GOLDEN_SIZE(msix_ui_ipc_hello_ack, 40, 4);
GOLDEN_OFFSET(msix_ui_ipc_hello_ack, nonce, 8);
GOLDEN_OFFSET(msix_ui_ipc_hello_ack, engine_name_size, 32);
GOLDEN_SIZE(msix_ui_ipc_view_open, 40, 4);
GOLDEN_OFFSET(msix_ui_ipc_view_open, query_size, 36);
GOLDEN_SIZE(msix_ui_ipc_pong, 16, 8);
GOLDEN_SIZE(msix_ui_ipc_view_state, 16, 4);
GOLDEN_SIZE(msix_ui_ipc_view_set, 32, 4);
GOLDEN_SIZE(msix_ui_ipc_view_ref, 8, 4);
GOLDEN_SIZE(msix_ui_ipc_ring, 32, 8);
GOLDEN_OFFSET(msix_ui_ipc_ring, generation, 8);
GOLDEN_SIZE(msix_ui_ipc_ring_ack, 16, 8);
GOLDEN_SIZE(msix_ui_ipc_frame_ready, 32, 8);
GOLDEN_OFFSET(msix_ui_ipc_frame_ready, seq, 16);
GOLDEN_SIZE(msix_ui_ipc_input, 56, 8);
GOLDEN_OFFSET(msix_ui_ipc_input, x, 24);
GOLDEN_OFFSET(msix_ui_ipc_input, text_size, 48);
GOLDEN_SIZE(msix_ui_ipc_cursor, 8, 4);
GOLDEN_SIZE(msix_ui_ipc_surface, 16, 4);
GOLDEN_SIZE(msix_ui_ipc_bridge, 8, 4);
GOLDEN_SIZE(msix_ui_ipc_device_reset, 8, 4);
GOLDEN_SIZE(msix_ui_ipc_ping, 8, 8);
GOLDEN_SIZE(msix_ui_ipc_error, 8, 4);

/* Versions. */
MSIX_RT_STATIC_ASSERT(MSIX_RT_ABI_VERSION == 0x00000001u, "ABI 0.1");
MSIX_RT_STATIC_ASSERT(MSIX_RT_VERSION_MAJOR(MSIX_RT_MAKE_VERSION(3, 7)) == 3u, "version major");
MSIX_RT_STATIC_ASSERT(MSIX_RT_VERSION_MINOR(MSIX_RT_MAKE_VERSION(3, 7)) == 7u, "version minor");

#endif /* MSIX_RT_ABI_GOLDEN_H */
