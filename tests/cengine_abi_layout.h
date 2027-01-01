// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

#include "include/cengine/cengine_draft.h"

#ifdef __cplusplus
#define CE_ABI_ASSERT static_assert
#define CE_ABI_ALIGNOF alignof
#else
#define CE_ABI_ASSERT _Static_assert
#define CE_ABI_ALIGNOF _Alignof
#endif

#define CE_ABI_TYPE(type, size, alignment)                \
    CE_ABI_ASSERT(sizeof(type) == (size), #type " size"); \
    CE_ABI_ASSERT(CE_ABI_ALIGNOF(type) == (alignment), #type " alignment")
#define CE_ABI_FIELD(type, field, offset, size)                                   \
    CE_ABI_ASSERT(offsetof(type, field) == (offset), #type "." #field " offset"); \
    CE_ABI_ASSERT(sizeof(((type*)0)->field) == (size), #type "." #field " width")

CE_ABI_ASSERT(sizeof(void*) == 8, "v2 targets Windows x64");
CE_ABI_TYPE(ce_status_t, 4, 4);
CE_ABI_TYPE(ce_request_t, 8, 8);

CE_ABI_TYPE(ce_runtime_desc_t, 48, 8);
CE_ABI_FIELD(ce_runtime_desc_t, struct_size, 0, 4);
CE_ABI_FIELD(ce_runtime_desc_t, api_version, 4, 4);
CE_ABI_FIELD(ce_runtime_desc_t, package_dir, 8, 8);
CE_ABI_FIELD(ce_runtime_desc_t, data_dir, 16, 8);
CE_ABI_FIELD(ce_runtime_desc_t, client_name, 24, 8);
CE_ABI_FIELD(ce_runtime_desc_t, features, 32, 4);
CE_ABI_FIELD(ce_runtime_desc_t, reserved, 36, 4);
CE_ABI_FIELD(ce_runtime_desc_t, settings_path, 40, 8);

// API 2.1 feature bits: the values are the ABI, so a renumbering is a break.
CE_ABI_ASSERT(CE_FEATURE_ISOLATED_HELPERS == (1u << 4), "CE_FEATURE_ISOLATED_HELPERS value");
CE_ABI_ASSERT(CE_FEATURE_PROCESS_TUNING == (1u << 5), "CE_FEATURE_PROCESS_TUNING value");
CE_ABI_ASSERT(CE_FEATURE_SELF_ROLE_HOST == (1u << 6), "CE_FEATURE_SELF_ROLE_HOST value");

CE_ABI_TYPE(ce_status_info_t, 96, 8);
CE_ABI_FIELD(ce_status_info_t, struct_size, 0, 4);
CE_ABI_FIELD(ce_status_info_t, runtime_state, 4, 4);
CE_ABI_FIELD(ce_status_info_t, recording_state, 8, 4);
CE_ABI_FIELD(ce_status_info_t, recording_mode, 12, 4);
CE_ABI_FIELD(ce_status_info_t, recording_id, 16, 8);
CE_ABI_FIELD(ce_status_info_t, helpers_ready, 24, 4);
CE_ABI_FIELD(ce_status_info_t, finalizing_count, 28, 4);
CE_ABI_FIELD(ce_status_info_t, settings_revision, 32, 8);
// API 2.3 telemetry: appended, so a 2.2 client's extent (40) still ends at settings_revision.
CE_ABI_FIELD(ce_status_info_t, recording_elapsed_us, 40, 8);
CE_ABI_FIELD(ce_status_info_t, recording_bytes, 48, 8);
CE_ABI_FIELD(ce_status_info_t, recording_bitrate_kbps, 56, 4);
CE_ABI_FIELD(ce_status_info_t, video_frames_dropped, 60, 4);
CE_ABI_FIELD(ce_status_info_t, video_frames_repeated, 64, 4);
CE_ABI_FIELD(ce_status_info_t, replay_fill_permille, 68, 4);
CE_ABI_FIELD(ce_status_info_t, output_free_bytes, 72, 8);
CE_ABI_FIELD(ce_status_info_t, streaming_available, 80, 4);
// API 2.4, in what 2.3 had reserved.
CE_ABI_FIELD(ce_status_info_t, recording_audio_warnings, 84, 4);
// API 2.5
CE_ABI_FIELD(ce_status_info_t, gpu_scheduling_stuck, 88, 4);
// API 2.7, in what 2.5 had reserved.
CE_ABI_FIELD(ce_status_info_t, recording_repair, 92, 4);

CE_ABI_TYPE(ce_target_info_t, 548, 4);
CE_ABI_FIELD(ce_target_info_t, struct_size, 0, 4);
CE_ABI_FIELD(ce_target_info_t, pid, 4, 4);
CE_ABI_FIELD(ce_target_info_t, process_name, 8, 256);
CE_ABI_FIELD(ce_target_info_t, profile_name, 264, 256);
CE_ABI_FIELD(ce_target_info_t, graphics_api, 520, 4);
CE_ABI_FIELD(ce_target_info_t, fg_kind, 524, 4);
CE_ABI_FIELD(ce_target_info_t, fg_factor, 528, 4);
CE_ABI_FIELD(ce_target_info_t, fps_milli, 532, 4);
CE_ABI_FIELD(ce_target_info_t, injected, 536, 4);
CE_ABI_FIELD(ce_target_info_t, overlay_visible, 540, 4);
CE_ABI_FIELD(ce_target_info_t, benchmark_active, 544, 4);

CE_ABI_TYPE(ce_resolved_paths_t, 6148, 4);
CE_ABI_FIELD(ce_resolved_paths_t, struct_size, 0, 4);
CE_ABI_FIELD(ce_resolved_paths_t, config_path, 4, 1024);
CE_ABI_FIELD(ce_resolved_paths_t, output_dir, 1028, 1024);
CE_ABI_FIELD(ce_resolved_paths_t, replay_dir, 2052, 1024);
CE_ABI_FIELD(ce_resolved_paths_t, screenshot_dir, 3076, 1024);
CE_ABI_FIELD(ce_resolved_paths_t, benchmark_dir, 4100, 1024);
CE_ABI_FIELD(ce_resolved_paths_t, session_log_dir, 5124, 1024);

CE_ABI_TYPE(ce_event_t, 112, 8);
CE_ABI_FIELD(ce_event_t, struct_size, 0, 4);
CE_ABI_FIELD(ce_event_t, type, 4, 4);
CE_ABI_FIELD(ce_event_t, sequence, 8, 8);
CE_ABI_FIELD(ce_event_t, time_us, 16, 8);
CE_ABI_FIELD(ce_event_t, request, 24, 8);
CE_ABI_FIELD(ce_event_t, status, 32, 4);
CE_ABI_FIELD(ce_event_t, reserved0, 36, 4);
CE_ABI_FIELD(ce_event_t, message, 40, 8);
CE_ABI_FIELD(ce_event_t, data, 48, 64);
CE_ABI_FIELD(ce_event_t, data.runtime.state, 48, 4);
CE_ABI_FIELD(ce_event_t, data.recording.recording_id, 48, 8);
CE_ABI_FIELD(ce_event_t, data.recording.state, 56, 4);
CE_ABI_FIELD(ce_event_t, data.recording.mode, 60, 4);
CE_ABI_FIELD(ce_event_t, data.recording.failure, 64, 4);
CE_ABI_FIELD(ce_event_t, data.finalized.recording_id, 48, 8);
CE_ABI_FIELD(ce_event_t, data.finalized.output_path, 56, 8);
CE_ABI_FIELD(ce_event_t, data.screenshot.paths, 48, 8);
CE_ABI_FIELD(ce_event_t, data.screenshot.path_count, 56, 4);
CE_ABI_FIELD(ce_event_t, data.settings.revision, 48, 8);
CE_ABI_FIELD(ce_event_t, data.settings.source, 56, 4);
CE_ABI_FIELD(ce_event_t, data.helper.helper, 48, 4);
CE_ABI_FIELD(ce_event_t, data.helper.state, 52, 4);
CE_ABI_FIELD(ce_event_t, data.hotkey.action, 48, 4);
CE_ABI_FIELD(ce_event_t, data.hotkey_captured.combo, 48, 8);
CE_ABI_FIELD(ce_event_t, data.dropped.count, 48, 8);
CE_ABI_FIELD(ce_event_t, data.reserved, 48, 64);

CE_ABI_TYPE(ce_settings_diagnostic_t, 32, 8);
CE_ABI_FIELD(ce_settings_diagnostic_t, struct_size, 0, 4);
CE_ABI_FIELD(ce_settings_diagnostic_t, severity, 4, 4);
CE_ABI_FIELD(ce_settings_diagnostic_t, section, 8, 8);
CE_ABI_FIELD(ce_settings_diagnostic_t, key, 16, 8);
CE_ABI_FIELD(ce_settings_diagnostic_t, message, 24, 8);

CE_ABI_TYPE(ce_setup_status_t, 28, 4);
CE_ABI_FIELD(ce_setup_status_t, struct_size, 0, 4);
CE_ABI_FIELD(ce_setup_status_t, sensor_driver_installed, 4, 4);
CE_ABI_FIELD(ce_setup_status_t, elevation_service_state, 8, 4);
CE_ABI_FIELD(ce_setup_status_t, client_autostart, 12, 4);
CE_ABI_FIELD(ce_setup_status_t, sensor_driver_offer, 16, 4);
CE_ABI_FIELD(ce_setup_status_t, launch_elevated, 20, 4);
CE_ABI_FIELD(ce_setup_status_t, elevation_service_preferred, 24, 4);

CE_ABI_TYPE(ce_monitor_info_t, 404, 4);
CE_ABI_FIELD(ce_monitor_info_t, id, 0, 256);
CE_ABI_FIELD(ce_monitor_info_t, name, 256, 128);
CE_ABI_FIELD(ce_monitor_info_t, left, 384, 4);
CE_ABI_FIELD(ce_monitor_info_t, top, 388, 4);
CE_ABI_FIELD(ce_monitor_info_t, right, 392, 4);
CE_ABI_FIELD(ce_monitor_info_t, bottom, 396, 4);
CE_ABI_FIELD(ce_monitor_info_t, primary, 400, 4);

CE_ABI_TYPE(ce_audio_endpoint_info_t, 392, 4);
CE_ABI_FIELD(ce_audio_endpoint_info_t, id, 0, 256);
CE_ABI_FIELD(ce_audio_endpoint_info_t, name, 256, 128);
CE_ABI_FIELD(ce_audio_endpoint_info_t, kind, 384, 4);
CE_ABI_FIELD(ce_audio_endpoint_info_t, is_default, 388, 4);

CE_ABI_TYPE(ce_camera_info_t, 388, 4);
CE_ABI_FIELD(ce_camera_info_t, id, 0, 256);
CE_ABI_FIELD(ce_camera_info_t, name, 256, 128);
CE_ABI_FIELD(ce_camera_info_t, is_default, 384, 4);

CE_ABI_TYPE(ce_encoder_info_t, 204, 4);
CE_ABI_FIELD(ce_encoder_info_t, id, 0, 64);
CE_ABI_FIELD(ce_encoder_info_t, name, 64, 128);
CE_ABI_FIELD(ce_encoder_info_t, codec, 192, 4);
CE_ABI_FIELD(ce_encoder_info_t, hardware, 196, 4);
CE_ABI_FIELD(ce_encoder_info_t, available, 200, 4);

CE_ABI_TYPE(ce_image_t, 40, 8);
CE_ABI_FIELD(ce_image_t, struct_size, 0, 4);
CE_ABI_FIELD(ce_image_t, width, 4, 4);
CE_ABI_FIELD(ce_image_t, height, 8, 4);
CE_ABI_FIELD(ce_image_t, stride, 12, 4);
CE_ABI_FIELD(ce_image_t, pixels, 16, 8);
CE_ABI_FIELD(ce_image_t, capacity, 24, 8);
CE_ABI_FIELD(ce_image_t, needed, 32, 8);

#undef CE_ABI_FIELD
#undef CE_ABI_TYPE
#undef CE_ABI_ALIGNOF
#undef CE_ABI_ASSERT
