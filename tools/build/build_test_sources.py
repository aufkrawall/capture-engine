

# Product units that unit_tests.exe compiles itself, and the lists' readers. build.py runs this fragment before
# build_compile_db.py.

# runtime/ units the tests-only build compiles; find_module_source("runtime", ...) resolves them.
TESTS_ONLY_PSEUDO_OVERLAY_SOURCES = (
    "pseudo_overlay.cpp",
    "pseudo_overlay_state.cpp",
    "pseudo_overlay_render.cpp",
    "pseudo_overlay_thread.cpp",
    "pseudo_overlay_sync.cpp",
)

TESTS_ONLY_SENSOR_SOURCES = (
    "sensor_plugin.cpp", "native_sensors.cpp", "nvapi_sensors.cpp", "pawnio_setup.cpp",
    "pawnio_setup_core.cpp", "pawnio_driver.cpp",
    "pawnio_workers.cpp", "gpu_hotspot.cpp", "clr_interop.cpp",
    "sensor_broker.cpp", "elevation_client.cpp", "startup_preferences.cpp", "startup_control.cpp",
    "startup_autostart.cpp", "elevation_setup.cpp", "elevation_runtime.cpp", "elevation_removal.cpp",
)

TESTS_ONLY_RUNTIME_SOURCES = (
    "recording_owner.cpp", "engine.cpp", "engine_lifecycle.cpp", "engine_recovery.cpp", "runtime.cpp",
    "store_settings_source.cpp",
    "settings_reader.cpp",
    "settings_introspection.cpp",
    "host_children.cpp", "role_thread_runs.cpp", "process_residue.cpp", "helper_transport.cpp", "hotkey_input_hook.cpp",
    "global_hotkeys.cpp", "device_enumeration.cpp", "inject_control.cpp", "screenshotter.cpp", "launch_command.cpp",
    "target_launcher.cpp", "desktop_overlay.cpp", "settings_store.cpp", "settings_file_writer.cpp",
    "setup_actions.cpp",
    "session_claim.cpp", "diagnostics_session.cpp",
    "engine_setup.cpp",
    "engine_telemetry.cpp", "session_readings.cpp", "stuck_gpu_scheduling.cpp", "sensor_read_times.cpp", "output_volume.cpp",
    "engine_capture.cpp", "engine_recording.cpp",
)

# libcengine foundations (llm-wiki/library, M4): the runtime event queue and the C ABI shim's entry
# points that need no engine. Compiled into unit_tests.exe only until the runtime module joins the
# product build. Tests and these sources share one image, hence CE_STATIC_LIBRARY (no dllimport).
RUNTIME_FOUNDATION_TEST_SOURCES = (
    "runtime/core/event_queue.cpp",
    "runtime/core/overlay_preview.cpp",
    "runtime/core/overlay_preview_config.cpp",
    "runtime/api/api_status.cpp",
    "runtime/api/api_version.cpp",
    "runtime/api/handle_registry.cpp",
    "runtime/api/runtime_desc.cpp",
    "runtime/api/capi_text.cpp",
    "runtime/api/runtime_package.cpp",
    "runtime/api/runtime_lifecycle.cpp",
    "runtime/api/runtime_status.cpp",
    "runtime/api/runtime_target.cpp",
    "runtime/api/runtime_hotkey_capture.cpp",
    "runtime/api/runtime_devices.cpp",
    "runtime/api/runtime_preview.cpp",
    "runtime/api/device_lists.cpp",
    "runtime/api/settings_introspect.cpp",
    "runtime/api/runtime_sensors.cpp",
    "runtime/api/runtime_commands.cpp",
    "runtime/api/runtime_events.cpp",
    "runtime/api/runtime_log.cpp",
    "runtime/api/runtime_settings.cpp",
    "runtime/api/monitor_list.cpp",
    "runtime/api/runtime_monitors.cpp",
)

# Pure frontend units (llm-wiki/library/05): command-line parser, auto-record script. They reference no
# ce_* function and no common/ code, so unit_tests.exe links them as they are. The web UI's own units follow
# the same rule: the HTTP parser, the JSON reader/writer, the secrets, the request gate, the event hub, the idle
# machine, the asset lookup and the route table are all socket-free and clock-injected (llm-wiki/webui.md).
# The production RuntimeFacade is the exception: webui_runtime_facade_capi.cpp calls the C API, which unit_tests.exe
# already links as one image (CE_STATIC_LIBRARY), together with the desktop-user open it calls; the apply answer a
# page reads is therefore tested over a ready runtime (test_cengine_api_settings.cpp), not only over a fake facade.
FRONTEND_TEST_SOURCES = (
    "frontend/agent/agent_host.cpp",
    "frontend/agent/agent_host_security.cpp",
    # The handle handover (agent_link.h DuplicateFileHandle): the one part of the tray-side agent that touches a second
    # process's handle table, split out of agent_host.cpp to keep that unit under the size ceiling.
    "frontend/agent/agent_host_handles.cpp",
    "frontend/agent/agent_paths.cpp",
    # The whole set of bodies as the agent process installs it: the test asks which op is left without a handler.
    "frontend/agent/agent_bodies.cpp",
    # list_windows (Games page, "Running windows"): the enumeration is injected, so the ranking and the record format run
    # over doubles.
    "frontend/agent/agent_windows.cpp",
    "frontend/agent/agent_discovery_ops.cpp",
    "frontend/agent/agent_file_ops.cpp",
    "frontend/agent/agent_pick_dialog.cpp",
    # The launch body: the process creation is injected, so unit_tests.exe links it and never starts a program.
    "frontend/agent/agent_launch.cpp",
    # The media segmenter (plan slice 2 item 2): a time range of one recording, re-muxed into the fragmented MP4 the
    # page's Media Source player appends. The session's cache folder is injected, so a test transcode writes under
    # %TEMP% and no segment is ever served from a real capture.
    "frontend/agent/agent_media_segment.cpp",
    # The FFmpeg re-muxing half of media_segment, split out of agent_media_segment.cpp to keep both under the file-size
    # ceiling: container I/O, seeking, audio pre-roll and fragmented MP4 output.
    "frontend/agent/agent_segment_build.cpp",
    # The segmenter's audio half (plan slice 2 item 2, the row's audio field): which track the segment carries, the copy
    # of one a browser plays, and the AAC encode of the others or of a CPU mix. Split out of the body above to keep both
    # under the file-size ceiling, and split at the seam a test can drive on its own: the codec policy is one function.
    "frontend/agent/agent_segment_audio.cpp",
    # The media probe (plan slice 2 item 1): libavformat is third-party, so a frontend unit may link it, and
    # unit_tests.exe already links the FFmpeg import libraries for the media tests. The fixtures are generated by the
    # test through the muxers, so nothing is checked in and no file is read from the tree.
    "frontend/agent/agent_probe_media.cpp",
    # The thumbnail body (plan slice 2 item 4): the shell's picture, the keyframe fallback and the 256 MiB cache. The
    # three producers are injected, so the body's decision tree is driven over doubles; the picture unit behind them
    # links WIC and the shell, and the cache unit is a folder under the test's own temporary directory.
    "frontend/agent/agent_thumbnail.cpp",
    "frontend/agent/agent_thumbnail_build.cpp",
    "frontend/agent/agent_thumbnail_cache.cpp",
    # The web UI's cache folder names, shared by the agent that writes into them and the routes that read back.
    "frontend/agent/agent_cache_folder.cpp",
    "frontend/agent/agent_thumbnail_image.cpp",
    "frontend/agent/agent_protocol.cpp",
    "frontend/agent/agent_server.cpp",
    # The game-manifest parsers the discovery agent calls: bytes in, plain data out, no file system and no process, so
    # unit_tests.exe links them exactly as the product does (plan slice 1C item 6).
    "frontend/agent/discovery_vdf.cpp",
    "frontend/agent/discovery_epic.cpp",
    "frontend/agent/discovery_xml.cpp",
    "frontend/agent/discovery_battlenet.cpp",
    # The discovery scan: the budget, the access seam with its Win32 implementation, the executable
    # ranking and the seven launcher readers (plan slice 1C, item 7). The scan itself reads only the injected access, so
    # unit_tests.exe links it over a synthetic machine with no real registry and no real game.
    "frontend/agent/discovery_access_win32.cpp",
    "frontend/agent/discovery_budget.cpp",
    "frontend/agent/discovery_exe.cpp",
    "frontend/agent/discovery_scan.cpp",
    "frontend/agent/discovery_sources.cpp",
    "frontend/agent/discovery_sources_registry.cpp",
    "frontend/app/auto_record.cpp",
    "frontend/app/command_line.cpp",
    "frontend/app/desktop_user_open.cpp",
    "frontend/app/instance_wake.cpp",
    "frontend/app/runtime_notice.cpp",
    "frontend/app/setup_model.cpp",
    # The tray menu's light/dark opt-in: the uxtheme calls are injected; one row sets the mode on this Windows and reads it back.
    "frontend/tray/tray_menu_theme.cpp",
    # The session's one desktop-user agent: a start-once and stop rule over an injected factory, so the lifetime rows
    # start no process, and the roots the agent may act on (ResolveAgentRoots over an injected read of the runtime's
    # folders, so the empty filter, the dedupe and the config_path exclusion have rows of their own). The server's own
    # session end (the idle timer) reaches the same teardown through the hook the rows below drive over the in-memory
    # transport (plan slice 1C item 3, "Start"/"Lifetime"/"Path confinement").
    "frontend/webui/webui_agent_session.cpp",
    # The confined read of a file the agent wrote into its cache (symlink, hard link and size proof), shared by the
    # thumbnail and the segment routes; driven through both routes' rows over files under %TEMP%.
    "frontend/webui/webui_agent_cache_file.cpp",
    # The two agent reads the Settings page's diagnostics use (a folder's entries, a file's tail) and those routes with
    # their redacted summary, over a fake AgentLink and injected identity.
    "frontend/webui/webui_agent_reads.cpp",
    "frontend/webui/webui_diagnostics_routes.cpp",
    "frontend/webui/webui_diagnostics_summary.cpp",
    "frontend/webui/webui_asset_bundle.cpp",
    "frontend/webui/webui_auth.cpp",
    "frontend/webui/webui_auth_random.cpp",
    # The Benchmarks page's serve paths (plan slice 3): the reports the settings' benchmarks folder holds, paged out of
    # the agent's folder listing, and one report's bytes over the handle the agent leased. Over a fake AgentLink that
    # duplicates a file the test opened itself, so no agent process and no benchmark folder is read.
    "frontend/webui/webui_benchmarks_routes.cpp",
    "frontend/webui/webui_audio_levels.cpp",
    "frontend/webui/webui_audio_routes.cpp",
    "frontend/webui/webui_camera_routes.cpp",
    # The page's event set (plan 5.6): the payload of each event and the plain-data translation the app's loop hands
    # over. Pure JSON and strings, so the payloads are golden-tested without a runtime or a socket.
    "frontend/webui/webui_events.cpp",
    # The Games page's four routes (plan slice 1C item 8): the cached scan and its rescan, the folder choice that previews
    # an add and the add that writes one profile through the facade's own apply. Over a fake facade and a fake AgentLink,
    # so no process starts and no folder is read.
    "frontend/webui/webui_games_add.cpp",
    "frontend/webui/webui_games_routes.cpp",
    "frontend/webui/webui_games_sources.cpp",
    # Whether a game an add names is running already (the restart hint for a late attach): the selector match is
    # pure, the process listing reads only this machine's process table.
    "frontend/webui/webui_running_programs.cpp",
    "frontend/webui/webui_health.cpp",
    # The hotkey capture routes (plan slice 1C item 8): two requests over the facade and the sentences each refusal
    # answers, tested without a socket.
    "frontend/webui/webui_hotkey_routes.cpp",
    "frontend/webui/webui_http_parse.cpp",
    "frontend/webui/webui_http_response.cpp",
    "frontend/webui/webui_idle.cpp",
    # The INI-name rules the settings routes and the Games page share: the name comparison, the writable name and
    # value, and the profile name a page makes out of typed text (plan slice 1C item 8). Pure, no socket and no clock.
    "frontend/webui/webui_ini_names.cpp",
    "frontend/webui/webui_json_read.cpp",
    "frontend/webui/webui_json_write.cpp",
    # Who performs a launch (this process or the desktop-user agent), with both sides injected so the route test needs
    # no runtime and no process.
    "frontend/webui/webui_launch.cpp",
    "frontend/webui/webui_layout.cpp",
    "frontend/webui/webui_layout_names.cpp",
    # The Library page's serve paths (plan slice 2 items 2 and 3): one byte range of a native MP4/MOV over the handle
    # the agent leased, and one media segment the agent wrote. Both are exercised over a fake AgentLink that duplicates
    # a file the test opened itself, so no agent process and no real capture is involved.
    "frontend/webui/webui_media_routes.cpp",
    "frontend/webui/webui_overlay_routes.cpp",
    "frontend/webui/webui_prefs.cpp",
    "frontend/webui/webui_prefs_file.cpp",
    "frontend/webui/webui_request_gate.cpp",
    "frontend/webui/webui_router.cpp",
    "frontend/webui/webui_runtime_facade_capi.cpp",
    "frontend/webui/webui_runtime_facade_settings.cpp",
    "frontend/webui/webui_runtime_names.cpp",
    "frontend/webui/webui_server.cpp",
    # The server's event publishing (plan 5.6), split out of webui_server.cpp at the file-size ceiling: one drain of
    # the events the app's loop hands over, and the settings revision the status sample announces.
    "frontend/webui/webui_server_events.cpp",
    "frontend/webui/webui_settings_routes.cpp",
    "frontend/webui/webui_setup_routes.cpp",
    "frontend/webui/webui_sse.cpp",
    # The Library tile's one route (plan slice 2 item 4): one cached picture per request, served from the agent's own
    # cache folder, over a fake facade and a scripted AgentLink, with the cache root injected so no test writes into the
    # account's %LOCALAPPDATA%.
    "frontend/webui/webui_thumbnail_routes.cpp",
    # The Library page's own routes (plan slice 2 item 5): the listing of the three settings folders, one file's probed
    # facts and one picture's bytes, then rename, recycle and reveal. The two units are driven over a fake facade and a
    # scripted AgentLink, so nothing lists a real folder, opens a real file or moves one.
    "frontend/webui/webui_library_actions.cpp",
    "frontend/webui/webui_library_routes.cpp",
    "frontend/webui/webui_transport_win.cpp",
    "frontend/webui/webui_worker_pool.cpp",
)

# Media-role units the unit tests drive through their own interface (no capture or desktop needed).
TESTS_ONLY_MEDIA_SOURCES = ("status_overlay_sync.cpp", "media_session_state.cpp", "media_role_context.cpp",
                            "media_gpu_priority_claims.cpp", "recording_recovery_role.cpp")
# The role host's per-process settings owner (captureengine/app); find_module_source("captureengine", ...) resolves it.
# mediaengine_loader.cpp is the media role's loader of mediaengine.dll; windows_gpu_scheduling.cpp answers its adapter
# LUID queries. test_mediaengine_loader.cpp includes the loader inside its own namespace, so it does not clash.
# The window heartbeat's Present-trace consumer (route-level tests) and the stall-trace sealer (fake seal and move).
TESTS_ONLY_DISPLAY_TIMING_SOURCES = ("present_progress_feed.cpp", "display_timing_session_reclaim.cpp",
                                     "display_stall_trace_sealer.cpp", "display_timing_presenters.cpp",
                                     "display_timing_generator.cpp")

TESTS_ONLY_APP_SOURCES = ("gpu_load_sampler.cpp", "role_configuration.cpp", "mediaengine_loader.cpp", "windows_gpu_scheduling.cpp")
# The logger role entry and its shared-ring source: the tests drive RunLoggerRole through injected rings.
TESTS_ONLY_LOGGER_SOURCES = ("logger_service.cpp", "logger_ring_source.cpp")
# The inject role (RunInjectRole) and its link closure: the tests run it on a thread over the in-memory channel. The
# role's whitelist-free configuration keeps InjectionManager from being constructed (inject_main.cpp, allowInjection).
TESTS_ONLY_INJECT_ROLE_SOURCES = (
    "inject_config.cpp", "inject_config_publication.cpp", "inject_lifecycle.cpp", "inject_main.cpp",
    "injection.cpp", "injection_inject.cpp", "injection_manager.cpp", "injection_ota_watchdog.cpp",
    "injection_process_exit.cpp", "injection_runtime_exclusion.cpp", "injection_security.cpp",
    "injection_startup_launch.cpp", "injection_wmi_events.cpp", "process_start_etw.cpp", "process_start_poll.cpp",
)

# The media role (RunMediaRole) and its link closure, the same units build_cengine.py links into cengine.dll: the tests
# run it on a thread over the in-memory channel (test_media_role_thread.cpp). media_process_host.cpp and
# process_loopback_worker_host.cpp belong to the helper process only and stay out. Units already listed above are not
# repeated here. frame_submission_inject.cpp and frame_submission_d3d11.cpp are compiled into
# test_frame_submission_adapters.cpp's own object (it includes them), so they stay out.
TESTS_ONLY_MEDIA_ROLE_SOURCES = (
    "background_close.cpp", "captured_hdr_game.cpp", "display_color.cpp", "dxgi_dup_capture.cpp",
    "inject_source_read.cpp",
    "media_main.cpp", "media_main_encoder_00_session.cpp", "media_main_encoder_00_session_diagnostics.cpp",
    "media_main_encoder_00_session_shutdown.cpp", "media_main_encoder_01_loop_start.cpp",
    "media_main_encoder_04_loop_wgc_target.cpp", "media_main_encoder_04_loop_wgc_target_pop.cpp",
    "media_main_encoder_04_loop_wgc_target_stats.cpp", "media_main_encoder_05a_loop_wgc_select.cpp",
    "media_main_encoder_05b_loop_wgc_select_uniform.cpp", "media_main_encoder_05c_loop_inject_select.cpp",
    "media_main_encoder_05d_loop_inject_horizon.cpp", "media_main_encoder_06_loop_startup.cpp",
    "media_main_encoder_06_loop_startup_inject.cpp", "media_main_encoder_06_loop_startup_warmup_sync.cpp",
    "media_main_encoder_07_loop_emit.cpp", "media_main_encoder_08_loop_encode.cpp",
    "media_main_encoder_09_loop_health.cpp", "media_main_encoder_10_mux_budget.cpp",
    "media_main_encoder_content_delay.cpp", "media_main_encoder_inject_display_timing.cpp",
    "media_main_priority.cpp", "media_main_recording.cpp", "media_main_start.cpp", "media_main_start_loop.cpp",
    "media_main_start_handover.cpp", "media_main_start_shutdown.cpp", "media_main_start_targets.cpp", "media_main_start_targets_config.cpp",
    "media_main_threads_inject.cpp",
    "media_main_threads_wgc.cpp", "media_main_wgc.cpp", "media_main_window.cpp", "media_role_entry.cpp",
    "program_output.cpp", "recording_progress_watch.cpp",
    "same_stamp_frames.cpp", "screen_grab_privacy_runtime.cpp", "screenshot.cpp", "screenshot_wgc.cpp", "source_display.cpp", "source_window.cpp",
    "wgc_border_access.cpp",
    "wgc_capture.cpp",
    "wgc_capture_duplication.cpp",
    "wgc_capture_frame.cpp", "wgc_capture_frame_pump.cpp", "wgc_capture_helpers.cpp",
    "wgc_capture_impl_format.cpp", "wgc_capture_impl_gpu_timing.cpp", "wgc_capture_impl_pool.cpp",
    "wgc_capture_init.cpp", "wgc_capture_pool.cpp", "wgc_capture_pool_budget.cpp", "wgc_capture_pool_copy.cpp",
    "wgc_capture_queue.cpp",
    "wgc_capture_raii_guards.cpp", "wgc_capture_retained_yuv.cpp", "wgc_capture_session.cpp",
    "wgc_capture_state.cpp", "wgc_capture_stats.cpp", "wgc_ended_capture.cpp",
)


def tests_only_captureengine_sources() -> List[str]:
    """captureengine/ units unit_tests.exe compiles itself (found by name). The compile and the tests-only
    warning about uncompiled product sources both read this one list."""
    return (sorted(STRICT_FP_SCREENSHOT_SOURCES) + list(TESTS_ONLY_SENSOR_SOURCES) + list(TESTS_ONLY_MEDIA_SOURCES)
            + list(TESTS_ONLY_MEDIA_ROLE_SOURCES) + list(TESTS_ONLY_APP_SOURCES) + list(TESTS_ONLY_LOGGER_SOURCES)
            + list(TESTS_ONLY_INJECT_ROLE_SOURCES) + list(TESTS_ONLY_DISPLAY_TIMING_SOURCES))


def tests_only_runtime_sources() -> List[str]:
    """runtime/ units unit_tests.exe compiles itself (found by name)."""
    return list(TESTS_ONLY_PSEUDO_OVERLAY_SOURCES) + list(TESTS_ONLY_RUNTIME_SOURCES)
