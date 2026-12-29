# Repo Map (code map)

Last cross-checked: 2026-10-02 (subsystem relayout, `tools/refactor/relayout.py`); `runtime/` added 2026-10-19 (libcengine M3)

How to find code:
- Every product module is `<module>/<subsystem>/`. Basenames are unique per module, so
  `git ls-files '*/<name>'` or a basename grep always finds a unit; tests use
  `ce::test_source::FindSource(module, name)` for the same reason.
- Includes are repo-root-relative (`#include "common/overlay/custom_overlay.h"`); same-directory
  includes stay bare. Every compile gets `-I<repo>`; there are no per-directory include paths.
- A file named `<stem>.cpp` with `<stem>_internal.h` and `<stem>_*.cpp` siblings is one logical unit
  split by size; source-policy tests read it whole (`tests/source_fragment_reader.h`).
- Topic pages (via `index.md`) explain behavior; this page only says where things are.

## Binaries

| Binary | Sources |
| --- | --- |
| `capture_hook_{x64,x86}.dll` (injected into games) | `hook/**` except `vulkan_layer/`, `shaders/` (`build_common.hook_dll_sources`) |
| `VK_LAYER_CE_overlay[_x86].dll`, `VK_LAYER_CE_gate[_x86].dll` | `hook/vulkan_layer/` + a named hook-core subset (`build_vulkan_layer.py`) |
| `captureengine.exe` (roles: controller, inject child, media process, logger, sensor bridge, installer setup) | `captureengine/**` + `common/**` + `frontend/**` (the app); the runtime only through the delay-loaded `cengine.dll` (`build_project.py`) |
| `cengine.dll` (the runtime and its C ABI) | `runtime/**` + `common/**` + the role-host units it shares (`build_cengine.CENGINE_ROLE_HOST_SOURCES`), exports fixed by `runtime/api/cengine.def`; also stages `sdk/` (developer guide `sdk/README.md`, CMake package from `sdk/cmake/`) and builds `samples/headless` with CMake against it (`tools/build/build_cengine.py`) |
| `mediaengine.dll` (encode, mux, audio) | `mediaengine/**` |
| `captureengine_elevation_service.exe` | `elevationservice/` |
| setup / uninstaller | `installer/` (`tools/installer_payload.py` packs the payload) |
| `unit_tests.exe` | `tests/` + `common/` + `mediaengine/` + the hook core (`build_common.HOOK_TEST_LINKED_DIRS/SOURCES`) + a named `captureengine/` and `runtime/` subset (`build_compile_db.TESTS_ONLY_*`) |
| graphics test apps | `testapp/` |

## hook/ - the injected runtime

| Dir | Owns |
| --- | --- |
| `runtime/` | DllMain and bootstrap (`main_*`), hook thread, host lifecycle, LoadLibrary/CreateProcess redirect, third-party overlay detection, fatal/external dumps, UE5 CVar redirection (`main_ue5*`), `HookLog` (`hook_common`), IPC client, freeze watchdog, `GraphicsHook` interface |
| `hooking/` | inline/IAT/vtable hook primitives, grouped thread-quiesced patch transactions (`hook_patch_transaction`, `inline_hook_entry_patch`), module pinning, export resolution |
| `wrappers/` | COM wrappers (DXGI factory/adapter/output/device/swapchain, D3D9/10/11 device + context), D3DKMT hook, Vulkan dispatch, Vulkan-on-DXGI FIFO present |
| `present/` | central DXGI Present routing (`dxgi_shared*`: hooks, present/present1, routing, Steam, resize), swapchain lifetime/flags/resize references, present heartbeat / stage cost / re-entry guard, interposer (Smooth Motion) tracking, Vulkan WSI tables |
| `d3d12/` | DX12 hook: ProcessFrame session (`dx12_hook_process*`; `stage1..5` = the former `Phase1..5`, still named so in older wiki text), PostSL render (`dx12_hook_postsl*`), ExecuteCommandLists (`_ecl*`), FFX overlay routes (`_ffx*`, `dx12_ffx_suspend_overlay`), Streamline FG transitions, queue adoption, swapchain create/tracking, overlay glue, `dx12_overlay_policy/` |
| `d3d11/`, `d3d9/`, `d3d8/`, `opengl/` | per-API hook: present, capture, overlay, sampler overrides |
| `ddraw/` | DirectDraw (all surface generations) + D3D6/7 devices, CPU composite, D3D7 sidecar, texture-stage shadow |
| `streamline/` | Streamline 1.x/2.x hooks, SL1->SL2 generation bridge (`streamline_bridge*`), DLSS-G options/OFF churn, PCL markers, OTA preferences |
| `ffx/` | FidelityFX API hooks (FSR FG): create/configure observation, context adoption, cached-pointer router |
| `ngx/` | NVNGX/DLSS hooks, DRS overrides (`dlss_fg_*`), OTA refusal, DLSS indicator, RTX Remix, RR hand-off |
| `fg/` | FG detection and the FG session state machine (`fg_session_state*`) |
| `overlay/` | custom overlay renderers per backend (`custom_overlay_*`), overlay adapter, graph and FG-metric policy, `overlay_compat` (third-party module identity), shader bytecode, cached renderer |
| `pacing/` | FPS limiter (`fps_limiter*`, `fps_limiter_detail/`), Reflex limiter, pacing trace/health |
| `metrics/` | system and GPU metrics, PC latency (`system_latency_*`), perf logger, benchmark, hook CPU cost |
| `overrides/` | sampler/LOD/mip overrides, vsync and graphics-config resolution, UE5 console layout/registry/redirect headers (the CVar policy itself is `common/graphics/ue5_cvar_override_policy.h`) |
| `sharpen/` | CAS/RCAS sharpen for D3D11/D3D12 + shared GPU-timeline policy |
| `capture/` | inject capture (`shared_capture*`), screenshot hook/worker |
| `vulkan_layer/` | the Vulkan layer DLL and its negotiation gate (`layer_gate`, `layer_participation`) |

## captureengine/ - the host process

| Dir | Owns |
| --- | --- |
| `app/` | entry and role dispatch (`main_entry`, which hands controller mode to `frontend/app/frontend_main.cpp`), `main_internal.h` globals for the role host, recording hotkey/toggle glue and the observer implementation (`main_recording`), status overlay sync, host metrics, mediaengine loader, the transitional v1 facade (`libcaptureengine*`) |
| `injection/` | process discovery (WMI events + `process_start_poll` fallback), injection, OTA watchdog, the inject role (`inject_main`: `ce::role::RunInjectRole`; `inject_process_host`: the helper process), config publication and per-target prewarm |
| `media/` | media role (`media_main*`: session, loop, WGC target selection, emit/encode/health; per-session state in `media_session_state` reached through `MediaState()` and bound per thread, DR-41; `thread_scope.h` for callbacks of shared units), WGC capture (`wgc_capture*`), DXGI duplication, screenshots, process-loopback worker host |
| `display_timing/` | ETW screen-change timing service (NVIDIA scheduled flips, Intel/AMD correlation, refresh bounds, health) |
| `sensors/` | sensor plugin and broker, LibreHardwareMonitor bridge (CLR host), PawnIO |
| `elevation/` | elevation service client/setup/runtime/removal, startup preferences and autostart |
| `diagnostics/` | external dump helper (+ WoW64 32-bit stacks), the logger role (`logger_service`: `ce::role::RunLoggerRole` over a `LoggerRingSource`; `logger_process_host`: the helper process) |
| `roles/` | `role_entries.h`: the role entries both hosts call, the helper process and the runtime's thread host (DR-38) |
| (root) | `.rc`, manifest, icons, `resource.h`, `config.ini.template` |

## frontend/ - the app shell (libcengine M4)

The CaptureEngine app's own UX: `app/frontend_main.cpp` (`FrontendMain`: its command line via
`app/command_line.*`, tray, console handler, `--launch`, `--auto-record`, restart and "already running"),
`app/auto_record.*`, `app/setup_requests.*` and `app/driver_prompts.*` (platform setup through `ce_setup_*`),
`tray/` (tray icon, menu, `tray_resources.h` icon ids). It drives the runtime only through
`include/cengine/cengine.hpp`; `frontend/**` includes `include/cengine/**` and `frontend/**` only (no exceptions),
and the build fails if a frontend object references `Log_*` or runtime internals. `WinMain`
(`captureengine/app/main_entry.cpp`) hands controller mode to `FrontendMain` before the role prelude, after
`TryWakeRunningFrontendFromLaunch` may have woken a running instance (`app/instance_wake.*`).

| Dir | Owns |
| --- | --- |
| `app/` | the app shell: command line, tray callbacks, console handler, auto-record, setup requests, the desktop-user open routes, the wake message and `log_change_gate.h` |
| `tray/` | the notification icon, its menu (default item "Open CaptureEngine"), the icon states and the wake-message receiver |
| `webui/` | the loopback web page (`llm-wiki/webui.md`): HTTP parser and serializer, bounded JSON, secrets, the request gate, the idle rule, the SSE hub, the poll loop, the winsock transport, the route table, the asset bundle and its RCDATA reader, the preferences file and the controller the app drives |
| `webui/assets/` | the page itself: `index.html`, `styles/*.css`, `js/*.js`, packed by `tools/build/pack_webui_assets.py` into `webui/generated/webui_bundle.bin` (RCDATA `IDR_WEBUI_BUNDLE`) |

## runtime/ - the engine units moved out of the controller (libcengine M3)

Linked into `cengine.dll` only (`llm-wiki/library/`, DR-32). Rules in
`tools/module_boundaries.json`: a subsystem includes its own files and `common/**` only; the
exact exceptions are the controller files still in `captureengine/app/` (M3 steps 2-6), the
recording owner's reach into children/settings, and role-host code shared with the runtime (DR-15; the
launcher's `captureengine/injection/injection.h`).

| Dir | Owns |
| --- | --- |
| `core/` | the engine: `core.h` (`Runtime`: Create/Submit/Status/Events/RequestShutdown/WaitStopped), `engine*.cpp` (engine thread: startup, loop, commands, shutdown, settings fan-out), `recording_owner` (children-backed `RecordingEffects`), `event_queue` (bounded runtime events), `runtime_create.cpp` (production assembly; the role-entry table `kProductionRoleEntries`), `helper_transport` (process or thread per role at create, DR-45), `runtime_internal.h` (parts/factory for tests) |
| `api/` | the C ABI shim (`include/cengine/`): status strings, version, descriptor validation, live handle registry |
| `recording/` | `recording_session` (request/live/failure state machine over `RecordingEffects`) |
| `children/` | `host_children` (helpers on a fixed transport per role, DR-37: spawned processes with authenticated endpoints, or runtime threads from `role_thread_runs`; active/retired helpers, shutdown) and `child_process_lifecycle.h` (its pure state machine over waitable tokens) |
| `settings/` | `settings_store` (transactional settings commit over `common/config/configuration_state.h`); the role host's per-process owner is `captureengine/app/role_configuration.*` |
| `desktop/` | GDI pseudo overlay (desktop/status display, `pseudo_overlay*`) owned by `desktop_overlay`, the low-level keyboard hotkey hook (`hotkey_input_hook`) and `global_hotkeys` (registration, reload, dispatch) |
| `inject/` | `inject_control` (`InjectControl` over an `InjectLink` the core adapts: the one overlay/benchmark toggle policy plus intent, in-game notification, health and failure-clearing transactions), `launch_command` (pure parsing of a deferred launch command line) and `target_launcher` (starts a game suspended and hooks it before it runs; the controller's `LaunchGameSuspended` delegates to it) |
| `screenshot/` | `screenshotter` (`Screenshotter`: desktop-overlay bracket, capture, result notification, paths) and `screenshot_capture` (the one binding to the media role's `TakeScreenshot`, an exact M7 boundary exception) |
| `platform/` | `main_vulkan_residency.h` (implicit Vulkan layer registration that outlives the process), `session_claim` (one runtime per Windows session), `diagnostics_session` (session directory, manifest, runtime log, crash dumps), `setup_actions*` (platform setup over `SetupBackend`) |

## common/ - shared by every binary

| Dir | Owns |
| --- | --- |
| `config/` | config model (`application_profile.h` owns profile selectors/routing/matching) and INI loader (`config_load_*` per section, `config_ini_reader`, text encoding), live-stream and face-camera config |
| `ipc/` | shared-memory ABI (`shared_defs.h` + `shared_defs_detail/`, ABI version in `abi_constants_and_config.h`), private IPC channels (`process_ipc*` with the `ce::role::RoleChannel`/`HelperClient` seam, `role_channel_memory` for thread-hosted roles), `role_context.h` (what a role takes from its host), elevation protocol, display-timing and A/V-sync channels |
| `capture/` | capture pipeline policy (`capture_policy/`, CFR grid, frame queue/timing, inject frame source/lease, retarget, reserved output, screen-grab privacy) |
| `crash/` | crash handler, dump writer, first-chance records, symbol store, WER adoption |
| `logging/` | `Log*` service logging with thread-bound sinks (`ce::log::Sink`/`SinkScope`, DR-40), `log_meter.h` (cadence gates), log privacy |
| `overlay/` | inject-overlay and pseudo-overlay policies, recording indicator, hotkey matcher, the seams the overlay renderer asks its host for (`overlay_renderer_seams.h`: log sink, process-alive query; installed by the hook's `DllMain` and by the Vulkan layer), and the API-agnostic overlay renderer core (`custom_overlay`: vertex/index builders and draw list, `custom_font` atlas, `overlay_cpu_raster`, `overlay_panel*` layout and drawing) |
| `graphics/` | mip/sharpen policy, Vulkan layer registration and target list, and policy headers shared by the hook and the host: NGX OTA (`ngx_ota_policy.h`), UE5 CVar override (`ue5_cvar_override_policy.h`), FG cost-probe bits (`fg_cost_probe_mask.h`) |
| `platform/` | paths, process identity, background window heartbeat (`window_heartbeat`), restricted child process, secure DLL loading, threading/RAII/ring-buffer primitives, build identity, byte-pattern scanner (hook-only), display-timing ETW provider plumbing shared with the elevation service (`display_timing_etw.h`) |
| `setup/` | startup and installer-setup argument policy |
| (root) | `build_version.h` (generated, untracked) |

## mediaengine/ - encode and mux (DLL)

| Dir | Owns |
| --- | --- |
| `engine/` | the `MediaEngine` class (`mediaengine.h` API; init, config, transport, timeline, recording start/stop, frame, audio thread/loop/pull units) and `mediaengine_instance` (all per-pipeline state of one pipeline, DR-42) |
| `audio/` | endpoint and app/process-loopback capture, encoder, resampler, ring buffer, latency probe, recovery/fault accounting, `audio_sync/` |
| `video/` | `video_encoder*` pipeline (options, configure, conversion, encode, write, finalize, streaming), face camera, cursor, metadata |
| `mux/` | Matroska timing, mux queue pressure, mux invariants |

## Build and tooling

`build.py` is a facade that execs the ordered units in `tools/build/` into one namespace:

| Unit | Role |
| --- | --- |
| `build_privacy.py` | profile-path redaction, `-ffile-prefix-map`, binary scrub, path-component scan |
| `build_common.py` | constants, compile flags (`make_cpp_cflags`), **source-tree layout helpers** (`module_sources`, `hook_dll_sources`, `hook_test_linked_sources`, `common_sources`, `find_module_source`), linker helpers |
| `build_bootstrap.py` | verification context, MSYS2/Python-tool bootstrap, download+verify, locking |
| `build_io.py` | workspace temp and atomic writes, copy/remove, `run_command`, build identity (`common/build_version.h`), failed-resume manifest |
| `build_fg_sdk.py` | FidelityFX/Streamline SDK headers and runtime DLLs |
| `build_linux_msys2.py` | Linux-host MSYS2 packages |
| `build_ffmpeg.py`, `build_toolchain.py` | FFmpeg build, MSYS2 env, job counts |
| `build_compile_db.py` | `compile_commands.json`, unit-test compile/link (`compile_tests`) |
| `build_tests.py` | unit tests, Python self-tests, integration tests, clang-tidy scope |
| `build_preflight.py` | verify preflight (file-size baseline, compile-db snapshot), format |
| `build_testapps.py`, `build_vulkan_layer.py`, `build_elevation_service.py`, `build_installer.py` | per-target builds |
| `build_project.py` | `compile_project`: common, hook DLL, mediaengine, captureengine + runtime + frontend |
| `build_project_finalize.py` | FG SDK, test apps, Vulkan layer, licenses, PE hardening, packaging |
| `build_corresponding_source.py`, `build_packaging.py`, `build_fuzz.py` | LGPL corresponding source, 7z/installer staging, the fuzz stage |
| `build_cli.py` | CLI dispatch and top-level orchestration |

Other tooling:
- `tools/config/` - clang-format, clang-tidy, clangd, flake8, pyright configuration.
- FFmpeg dependency closure: `tools/ffmpeg_dependencies.{json,py}`, `dependency_build_policy.py`,
  `dependency_pgp.py` + `pgp-keys/`, `source_download.py`, `rehearse_dependency_closure.py`.
- `tools/refactor/` - one-shot refactoring scripts: `relayout.py` (this layout; mapping in
  `build/relayout_mapping.json` after a run), `preprocess_fingerprint.py` (proves a pure move left
  every TU's preprocessed output byte-identical), `syntax_check.py` (seconds-fast `-fsyntax-only` of changed
  product TUs), `remove_unused.py` (deletes compiler-proven dead statics from a clang_tidy.log), older
  splitter/de-inline scripts.
- `tools/analysis/`, `tools/tracing/` - capture A/V analysis, DX12/GPU tracing.
- Baselines: `tools/clang_tidy_baseline.json`, `tools/file_size_baseline.json`,
  `tools/source_line_length_baseline.json`.

Output paths: `installed/captureengine/` (runtime + `logs/<session>/`), `installed/testapp/`,
`build/packages/` (installer), `build/verification/` (gate summaries), `compile_commands.json` (repo root).

## High-risk areas (read the topic page first)

| Area | Where | Topic page |
| --- | --- | --- |
| Shared-memory ABI | `common/ipc/shared_defs*` | `process-ipc.md` |
| Injection and inject child | `captureengine/injection/`, `hook/runtime/main_host_lifecycle.cpp` | `dx12-injection-bootstrap.md`, `process-ipc.md` |
| Present routing | `hook/present/dxgi_shared*` | `overlay-rendering.md` |
| DX12 overlay + FG transitions | `hook/d3d12/`, `hook/d3d12/dx12_overlay_policy/`, `hook/streamline/streamline_runtime_policy.h` | `frame-generation/` |
| Hook patching | `hook/hooking/` (`inline_hook_entry_patch.cpp` writes live code) | `known-debt.md` |
| Third-party overlay identity | `hook/overlay/overlay_compat*`, `hook/runtime/main_overlay_detect.cpp` | `dx12-overlay-third-party-coexistence.md` |
| DLSS driver settings | `hook/ngx/ngx_drs_override*` | `frame-generation/dlss-driver-settings.md` |
| Vulkan layer | `hook/vulkan_layer/` (`layer_gate`, `layer_participation`, `layer_ipc`, `layer_sharpen*`) | `vulkan-*.md`, `post-processing-sharpen.md` |
| Display timing | `captureengine/display_timing/` | `display-change-timing.md` |
| CFR/audio pipeline | `mediaengine/engine/`, `mediaengine/audio/`, `common/capture/capture_policy/` | `cfr-capture-sync.md`, `multi-audio-capture.md` |
| Sensors | `captureengine/sensors/` | `overlay-host-telemetry.md` |
| Elevation, installer | `elevationservice/`, `captureengine/elevation/`, `installer/` | `elevation-and-startup.md`, `installer.md` |

## Practical notes

- DX12 overlay, injection and FG behavior spans `captureengine/`, `hook/` and `tests/`; do not
  reason about one in isolation.
- `build.py` compiles test sources on non-test builds too, so `compile_commands.json` stays useful.
- `tests/unit_tests.exe` runs from the repo root (runtime DLLs are copied beside it).
- New hook units in `fg/ metrics/ overlay/ overrides/ pacing/ present/ sharpen/` link into the unit
  tests automatically; elsewhere add them to `HOOK_TEST_LINKED_SOURCES` if a test needs them.
- Python unit families (`build_*.py`, `<tool>_*.py`) are linted through their facades.
- Public docs: `README.md` is the user guide (install, quick start, anti-cheat, profiles, features, known issues);
  internals for contributors and reviewers live in `docs/technical-overview.md`. When a change alters user-visible
  behavior, defaults or architecture, update the matching one; each detail lives in only one of them.
