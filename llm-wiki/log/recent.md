# llm-wiki Log

### 2026-12-15 - `vulkan_fg_switch_test` provider present crash contained; `-fms-extensions` for MS SEH in test apps

- Follow-up to the ReShade/DXGI entry below: the *second* crash (`0xC0000005` inside `amd_fidelityfx_vk`
  reached from `PresentSwapchainImage` -> `pOutQueuePresentKHR`) was pinned down and contained. It is a
  steady-state provider fault, not a transition one - one capture died 4 frames after `event=target-activated`,
  another at frame ~600 after 148 healthy interpolated frames, `rsi=0` on an `inc qword ptr [rsi+38h]` at
  `ffxQuery+0x26e99`.
- Evidence that it is not our Vulkan usage: 6 `--vk-debug` runs produced no VUID errors at all (only loader
  `severity=info` lines); `uf` of the installed PDB shows `PresentSwapchainImage+0x103` is the instruction after
  the indirect `queuePresent` call, so the fault is inside the provider and not in `pOutGetLastPresentCountFFXAPI`;
  the process had no CaptureEngine layer loaded (`VK_LAYER_CE*` absent from the app log) even though CE was running.
- Containment (`testapp/vulkan_fg_switch_wsi.cpp`): FidelityFX-owned present runs under `__try`/`__except` with a
  hardware-fault-only filter (`EXCEPTION_CONTINUE_SEARCH` for everything else so C++ exceptions still unwind).
  On a fault: `ERROR FidelityFX replacement Present faulted code=... at=... address=...`, then a second line with
  frame/image/handle/route, `VK_ERROR_UNKNOWN` returned, `RenderFrame failed without device loss; stopping`, and
  `AbandonFidelityFxAfterProviderFault()` in `Cleanup()` drops `functions`/`replacement` and the provider-owned
  handle first, so no provider teardown call (DestroyContext, replacement destroy, Dispatch, Configure) can reach
  the broken state. `[FG-SUMMARY]` gained `providerPresentFaults=`; the app exits 2 instead of dying with an AV.
- Verified twice: fault injection through the guarded call (`CE_TEST_PRESENT_FAULT`, temporary, removed again)
  gave `faulted code=0xc0000005 at=...fidffx...+0x...` + `providerPresentFaults=1` + exit 2 with no WER crash, and
  the normal path still runs `generated=139` frames with `providerPresentFaults=0`. Ten guarded
  borderless `--duration 10` runs afterwards were all clean (`providerPresentFaults=0`), so the guard has
  not yet been observed on a *natural* fault - the injection run is its evidence for now.
- Build: the guard needs `-fms-extensions` for the Vulkan FG app's units
  (`tools/build/build_testapps.py: vulkan_fg_cflags`). `__SEH__` is already the default unwind model for this
  target, so only syntax support is added; no ABI or exception-model change. `--gtest-filter=VulkanFg*` passed.
- New diagnostic switch (not a fix): `[Vulkan] ffx_async_workloads` / `--ffx-async-workloads` /
  `--no-ffx-async-workloads` toggles `FFX_FRAMEGENERATION_ENABLE_ASYNC_WORKLOAD_SUPPORT` and
  `configure.allowAsyncWorkloads`. A 10-run A/B was 0/10 in *both* arms, so the option stays a coverage switch and
  the fault must not be attributed to async workloads.
- Measurement caveat for future work: the bare crash rate is low and bursty (seen as 3 of 8 borderless runs earlier,
  then 0/10, then 1/6, then 1/8), so proving any rate change for this fault needs a long soak, not a short A/B.

### 2026-12-15 - `vulkan_fg_switch_test.exe` crash: app-directory ReShade `dxgi.dll` hijacked the DXGI probe; second FFX present crash found (contained in the entry above)

- User report: `installed/testapp/vulkan_fg_switch_test.exe` crashed with no capture engine injecting, while
  `vulkan_test.exe` and other Vulkan games were fine. Evidence used: `vulkan_fg_switch_test.log` (ended right after
  `Async FidelityFX Vulkan runtime preload finished`), WER event 1000 (`nvwgf2umx.dll` 32.0.16.2147 +0x8cf3e4,
  `0xC0000005`), and `ReShade.log`.
- Root cause: `installed/testapp/dxgi.dll` is crosire's ReShade 6.8.0.2158 (untracked; the build deploys no such
  file) for the Direct3D test apps, and `[ThirdParty] reshade_dll_path` is empty, so nothing injected it. `ReShade.log`
  and the app log share PID 5656, so the proxy was mapped into the *Vulkan* app: `slInit` -> NVAPI resolves
  `dxgi.dll` by bare name (cdb thread-0 stack: `nvapi64_impl` < `sl_interposer` <
  `vulkan_fg_switch_test!InitializeStreamlineBeforeVulkan`), the executable-directory copy won the race against the
  system copy, ReShade hooked D3D12, and the process died in the NVIDIA D3D UMD after `sl.common` created its D3D12
  display-probe device. Plain `vulkan_test.exe` links no Streamline/NVAPI, so it never loads DXGI and never sees the
  proxy.
- Fix: `PinSystemDxgi()` maps `%SystemRoot%\System32\dxgi.dll` by full path with `LOAD_LIBRARY_SEARCH_SYSTEM32` as the
  first statement of `InitializeStreamlineBeforeVulkan()`, so the later bare-name lookup reuses the system module.
  Logs `[FG-DIAG] DXGI pin before slInit pinned=1 appProxy=1 path='C:\WINDOWS\system32\dxgi.dll'` before
  `slInit(before Vulkan)`. Reuse semantics verified in a scratch-folder probe with a ReShade copy present: pinned and
  bare-name lookups return the same System32 module, proxy not reached. Do not replace it with
  `SetDefaultDllDirectories` (vendor runtimes load from the executable directory by name).
- Baseline before the fix: 7 runs (6 windowed, 1 borderless) all clean; after the fix, 3 of 8 borderless runs exposed
  a *second*, unrelated crash: `amd_fidelityfx_vk!ffxQuery+0x26e99` `inc qword ptr [rsi+38h]` with `rsi=0`, reached
  from `PresentSwapchainImage` -> `pOutQueuePresentKHR` 4-10 frames after `event=target-activated`
  (`callbackRoute=application`, `routeChanged=0`, all FFX callbacks before it `FFX_API_RETURN_OK`). Rate measured on
  the current binary: 1 of 6 borderless `--duration 8` runs. Left open in `vulkan-fg-switch-test.md` (Open
  Questions) - it may be the provider's swapchain pointer that `DestroyFidelityFxContexts` already documents as
  dereferenceable after presenter retirement. Contained by the SEH guard recorded in the entry above.
- Toolchain notes: the closing gate `python build.py --incremental --run-tests --skip-updates --concise` builds and
  runs the native tests but then fails three Python tool self-tests because `yaml` is not importable from
  `C:\Program Files\Python315`, and test apps are compiled in finalize, which is skipped; `--gtest-filter=...` skips
  the Python stage by design and reached finalize (`BUILD_RC=0`, test app relinked). `--lint` cannot install
  flake8/black/pyright (pip is denied `AppData\Roaming\Python`), and the local clang-format binary is newer than the
  one the tree was formatted with: `--format` rewrote 2,011 files and had to be reverted with `git checkout -- .`, so
  treat a single-file clang-format finding here as version drift, not a real style error.

### 2026-12-15 - Stable release v0.1.7167 (run 49473264995); preflight refused main three times first

- `python tools/stable_release.py dispatch` ran the job's preflight locally before anything dispatched and refused
  three times, each a failure the job would have hit minutes in: flake8 E501 on three lines in
  `tools/tests/webui_player_harness.py` (regressed in `37a4ca39`, fixed in `6c23a269`), then clang-tidy
  `bugprone-nondeterministic-pointer-iteration-order` as a *new* check with 3 findings in the FFX context scans
  (`37c5f696`, justified `NOLINTNEXTLINE` - the loops only raise existence flags) and
  `bugprone-suspicious-include` 4 > 3 for the `amdxcffx_backend.cpp` fake (`a6bb7501`, silenced at the include;
  the baseline only gained the new unit in its scope, 1820 -> 1821).
- The run then succeeded in 51 min 58 s from `a6bb7501`: preflight 15.8 s, FFmpeg closure, `--verify --verify-clean`
  with 1821-TU clang-tidy (155 findings, none above baseline), six assets attested. `gh attestation verify`
  passes on all six; regenerated 0.1.7167 notes matched the published body. Promotion landed as PR #21
  (`bf961cfd`).
- Operational note: the first manually started runner conflicted with the session of the listener that the
  previous, hard-killed run had left behind (`A session for this runner already exists`, broker 409) and only
  reconnected after ~2.5 min of 30 s retries; the API showed `online` while it was still retrying and `offline`
  once the stale session expired, so wait for `Runner reconnected` in `runner-console.log` before dispatching.

### 2026-12-15 - Overlay size slider (`Overlay.scale` 50–300%) with live atlas reload, and WebUI picker folder memory

- Three self-contained commits (`2361d0b8`, `cfd47cc7`, `01c786f9`; `webui.md`, `overlay-rendering.md`, `configuration.md`):
  1. **WebUI file/folder picker memory (`2361d0b8`):** moved `IFileDialog::SetClientGuid` immediately after `CoCreateInstance` (before `GetOptions`/`SetOptions`) in `agent_pick_dialog.cpp` and persisted server-owned `last_folder_dir`, `last_program_dir`, and `last_dll_dir` in `webui_prefs.json` (never exposed to or writable by `/api/v1/prefs`, synchronized via `PreferencesStore::Update`).
  2. **`[Overlay] scale` + live atlas reload (`cfd47cc7`, ABI 83):** replaced `Overlay.font_size` with `Overlay.scale` (50–300%, 1% steps, default 100%, multiplied on top of Windows display DPI; silent legacy `font_size` fallback in `config_load_overlay.cpp`), and added `Renderer::ReloadFont` + `RendererBackend::UpdateFontTexture` across DX8–DX12, `DX12DescFreeBackend`, D3D7 (with auxiliary generation tracking), OpenGL, Vulkan, and `CpuRasterBackend` so scale, font, font weight, and outline thickness apply live immediately after Apply.
  3. **WebUI `slider` widget (`01c786f9`):** added `LayoutWidget::kSlider` (`slider`) pairing an accessible `<input type="range">` (with a default-value `<datalist>` tick mark) with the synced dot-decimal numeric stepper, moved `buildPath` to `rows_collections.js`, and placed `Overlay.scale` ("Overlay size") in Basic Overlay settings.

### 2026-12-14 - Alan Wake 2 + OptiScaler / DLSS Enabler 2x/4x overlay loss, MFG tearing `outputFps` inflation, and 240 Hz graph scroll clamping

- User session `dargo4` (build 0.1.7166, RX 9070 XT, Alan Wake 2 DX12 + OptiScaler + DLSS Enabler 2x/3x/4x MFG + RTSS): overlay disappeared ingame in 2x and 4x modes and returned in menus (3x MFG worked), frametime graph looked erratic at the end, and PID 14320 crashed (`crash_external_fatal_exit_NtTerminateProcess_c0000005_bbde10db.dmp`).
- Root causes & fixes (`266445bd`, `efd45f50`, `b48b5d2f`; `dxgi-late-overlay-injection.md`):
  1. **Compute-only FFX inside Streamline (`266445bd`, `b48b5d2f`):** in 2x/4x modes, `sl.dlss_g.dll` stayed the sole DXGI presenter while `nv.sl.dlss_g.thread.dlssg` ran `amd_fidelityfx_framegeneration_dx12.dll` purely as a compute interpolator (`effectId=0x20000`, no FFX swapchain context, `swapChain=null`, `presentCallback=null`). CE treated it as native FSR FG taking over presentation, suspended PostSL (`postsl-inactive`) and forced `syncInit=false`, blanking the overlay until menu `SL OFF` (up to 4,113 frames / 16.9 s). Fixed with `ShouldTreatFFXConfigureAsStreamlineHostedAuxiliaryCompute` / `ShouldBypassNativeFSRTeardownForDestroyedContext`, unit tests (`FFXApiParsingTest.StreamlineHostedComputeOnlyFFXDoesNotHijackActiveDLSSG`), and two WARP DX12 FG flow scenarios (`FlowDLSSGApiTool.StreamlineHostedComputeOnlyFFXPreservesOverlayAcross2x3x4xModes`, `FlowDLSSGApiTool.StreamlineHostedToolCopyComputeOnlyFFXAndSwitchToNativeFSR`).
  2. **Tearing 3x/4x MFG rate inflation & 240 Hz graph clamping (`efd45f50`):** with VSync off (`sync=0 flags=0x200`, `hsyncDpcMpo`), 3x MFG scanned out `{2.0, 2.0, 9.3}` ms bursts (`mean=4.43 ms` / ~226 FPS, `p50=2.0 ms`); `CadenceIntervalRing`'s `4 * median` cutoff discarded every 9.3 ms slot and published 491–549 FPS. Anchored outlier rejection at `max(4 * median, 2 * p80)` (`n >= 10`). Also raised `GraphScrollCursor`'s display-change lead cap (`kMaxCadenceLeadSlots = 16`) and used `boundedLead` in `target` so 240 Hz+ telemetry latency (~36 ms = 8.6 slots) no longer pins against `newest` (~50% holds / ~20% jumps), and metered `Streamline Hook: Resolved feature hooks after loaded-module scan` with `ChangeGate`.
  3. **PID 14320 dump:** external `0xC0000005` null read (`[rax+0x20]`, `rax=0`) at `OptiScaler\streamline\sl.dlss_g.dll + 0x3f429` (`dlfg.cpp`) on `nv.sl.dlss_g.thread.dlssg`, with no CE frames in the faulting call chain.
- Pending: user hardware retest on Alan Wake 2 + OptiScaler + DLSS Enabler (2x/3x/4x MFG, RX 9070 XT).

### 2026-12-14 - Home-to-Library direct open, Basic-tier fragmented MP4, 8 overlay positions, vertical narrow band, and WGC screenshot capture_method

- Five user-requested UX/overlay/screenshot improvements landed as self-contained commits (`37a4ca39`, `65298b1a`, `ccd65caa`, `e1e79d25`, `8e8ea376`):
  1. **Home recent tiles open directly in Library (`37a4ca39`):** `home.js` passes the clicked item's path to one-shot `ce.library.openPath(path)` before `#library` navigation (refusing `inProgress` tiles with a toast); `library.js` opens the matching entry in the lightbox once `GET api/v1/library` completes (`HOME_OPEN_HARNESS`, `test_8i_home_recent_tile_opens_entry_in_library`).
  2. **`Output.fragmented_mp4` promoted to Basic WebUI tier (`65298b1a`):** moved from `expert` to `basic` in `settings_layout.json` and gated via `WithDependsOn(..., "Output.container", "mp4", "mov")` so MKV stays uncluttered while MP4/MOV users see it immediately.
  3. **Overlay Position + 4 edge-center anchors (`ccd65caa`, ABI 81):** added `TopCenter`, `BottomCenter`, `LeftCenter`, `RightCenter` to `OverlayPosition`, shared `ParseOverlayPosition` / `ResolveOverlayOrigin` in `common/overlay/overlay_position.h` across hook and preview, renamed WebUI Corner -> Position and Distance from the corner -> Distance from the edge.
  4. **Narrow band - horizontal & vertical (`e1e79d25`, ABI 82):** renamed `strip` to "Narrow band - horizontal", added `OverlayLayout::StripVertical` (`layout=strip_vertical`, `BuildStripVertical` stacking strip cells in one narrow column with horizontal rules and per-cell heights), switched `Overlay.layout` widget to `select`, and sized preview canvas (`960x540`).
  5. **`[Screenshot] capture_method` (`8e8ea376`):** added profile-overridable `auto` | `wgc_monitor` | `wgc_window` (`Screenshotter` resolves foreground -> hooked -> global profile; `TakeScreenshot` bypasses `TryHookScreenshot` for explicit WGC modes while preserving native HDR AVIF and calibrated SDR tone-mapping; `auto` HDR retake now also targets `hookMonitor`). Hardware test pending for live WGC HDR screenshot on multi-monitor setups.

### 2026-12-14 - Elevated Setup & `--ce-setup` left stale HKLM Vulkan implicit-layer entries after upgrades

- User session `20261214_031729` (build 0.1.7705, GeForce, Alan Wake 2 with OptiScaler `DLSSG via Streamline` -> `FSR FG` and `XeFG`, installed with elevated setup + elevation service): both FG runs were clean (`skip=0`, `stallCount=0`, ~21 us FSR / ~120 us XeFG Present overhead), but `captureengine.log` warned `[VulkanReg] Stale CaptureEngine layer in HKLM/{64,32}-bit: ...\vulkan_layers\b7696\VK_LAYER_CE_overlay*.json`.
- Root cause: `b7696` had been registered in `HKLM` during an earlier elevated run. Subsequent elevated installs ran `PreStageVulkanLayerDirectory` (deleting `b7696` on disk) but never pruned stale CE-owned `HKLM\SOFTWARE\Khronos\Vulkan\ImplicitLayers` values (only `engine_uninstall.cpp` cleaned them), and unelevated CE with the elevation service could only warn.
- Fix (`802ce9fd` + follow-up; `installer.md`, `elevation-and-startup.md`): shared `RemoveOwnedImplicitLayerValuesAt` / `RemoveOwnedHklmImplicitLayerValues` in `installer/files.cpp` + `SelectInstallHklmVulkanRetention` in `installer/install_policy.h` called from `RegisterInstallation`, plus `ce::vulkan_layer::RemoveOwnedHklmRegistrations()` (`BuildHklmCleanupScopes`) called from elevated `--ce-setup` / `--ce-installer-setup` when `desired.elevated` is false. Tests: `InstallerPolicyTest.*`, `InstallerFilesTest.OwnedImplicitLayerRegistryPruningRespectsRetentionAndForeignEntries`, `VulkanLayerRegistrationTest.BuildHklmCleanupScopesTargetsOnlyHklmViewsAndNeverHkcu`.

### 2026-12-13 - Alan Wake 2 + OptiScaler Streamline DLSS-G / MFG stayed Status: OFF (co-resident `slSetTagForFrame` wiped)

- Follow-up user retest (build 0.1.7704, same RX 9070 XT / Alan Wake 2 / OptiScaler `FFX + Enabler` 3x MFG / RTSS setup): the 0.x FPS freeze was resolved (smooth native 101.2 FPS, deep-body DXGI hooks + PostSL 100% render rate), but OptiScaler stayed `Status: OFF` / `FG Off` despite `DLSSG Settings: Default (3X)`.
- Root cause: Alan Wake 2's Streamline 2.7.0 (`sl.interposer.dll`/`sl.common.dll`) and OptiScaler's bundled Streamline 2.14.16-rc2 (`OptiScaler\streamline\`) are loaded simultaneously. CE inline-hooked `OptiScaler\streamline\sl.interposer.dll!slSetTagForFrame`, then `InstallHooksForModule` visited `OptiScaler\streamline\sl.common.dll`, treated `installedModuleMask` as stale, and wiped every core slot outside `GetModuleHandleA("sl.interposer.dll"/"sl.common.dll")` — clearing `streamline_hook_g_Original_slSetTagForFrame` to `null` while its entry JMP stayed active, so every OptiScaler `slSetTagForFrame` call returned `eErrorInvalidState` (38). Also fixed dual-loaded `amd_fidelityfx_framegeneration_dx12.dll` + `_vk.dll` clobbering global FFX originals/VEH, internal DX11/DX12 temp probes entering OptiScaler's `dxgi.dll`/`sl.interposer.dll`, and RTSS ECL log ping-pong.
- Fixes (`6d43381f`, `0ff1432f`, `890e27cf`; `dxgi-late-overlay-injection.md`): `streamline_core_reload_policy.h` (`StreamlineCoreReloadPolicyTest.*`), `ShouldSkipFFXModuleForActiveGraphicsApi` + VK VEH exclusion (`FFXApiParsingTest.*`), `ShouldBypassThirdPartyDXGIProxyForInternalProbe` + system `dxgi.dll` probe routing (`Dx12FactorySlotPolicyTest.*`), lossless `slDLSSGSetOptions`/`slReflexSetOptions` pass-through, and stream-keyed `s_overlayCallerGate`.
- Pending: user hardware retest on Alan Wake 2 + OptiScaler `FFX + Enabler` (2x/3x/4x MFG).

### 2026-12-13 - Alan Wake 2 + OptiScaler Streamline DLSS-G / 3x MFG froze to sub-1 FPS slideshows

- User report (Alan Wake 2 DX12, RX 9070 XT, OptiScaler `FG Input=DLSSG via Streamline`, `FG Output=DLSSG` / `FFX + Enabler` 3x MFG, RTSS, build 0.1.7697): OptiScaler showed `Status: OFF` in menus and gameplay collapsed to 0.03-0.12 FPS frozen slideshows (`[SCANOUT STALL]`, `sl.dlss_g.dll` waiting 30 ms/Present in `KERNELBASE.dll`).
- Root causes: (1) `DX11Hook::Init()`'s WARP temp swapchain returned a `sl::DXGISwapChain` proxy; `DXGIShared::InstallHooks` claimed `sl.interposer.dll`'s vtable and hooked its `SetColorSpace1`, causing `ShouldRetryPresentInlineHookInstall()` to skip deep-body installation on the real system-DXGI swapchain and forcing `CWrapDXGISwapChain` onto Streamline's chain; (2) when `SL FG` turned ON on gameplay resume, nested distinct-swapchain proxy presents (`outer -> inner`) hit `DetourPresent`'s early `isReentrant` guard with null trampoline/bypass and returned `S_OK` without presenting; (3) `OptiScaler\streamline\sl.dlss_g.dll` / `sl.interposer.dll` matched the `"optiscaler"` overlay folder token and were skipped by below-chain originator walks.
- Fixes (`e24a7f75`, `33ead822`, `4c3e98ef`; `dxgi-late-overlay-injection.md`): included Streamline runtime modules in `IsFrameGenerationRuntimeModulePath`, refused FG proxy swapchain vtable/SetColorSpace1/inline hooks via `IsFrameGenerationProxySwapchainMethodPath` and scoped Present retry to the target swapchain's vtable (`ScopePresentMethodViewsToVTable`), and added `ScopedVTableCall::IsReceiverActiveInEnclosingCall` + `TryForwardReentrantPresent[1]VTableCall` so non-cyclic nested vtable presents forward cleanly while true cycles break safely with logging.
- Pending: user hardware retest on Alan Wake 2 + OptiScaler DLSS-G / MFG.

### 2026-12-13 - Home "Active game" showed Graphics API None / 0 fps (hook published neither)

- User session `20261213_111110` (build 0.1.7700, Heroes of the Storm, DXUP `DX11 -> DX12`): hook log had the label transition and the overlay drew 21 fps, but Home's card read `None` / `0 fps`. Cause: `InjectTelemetrySource::DescribeTarget` read `CaptureState::currentFPS`, which only the Vulkan layer's never-called `LayerIPC_UpdateFrameTiming` wrote (media zeroes it), and left `graphicsApi` at its "not reported" default - nothing in `hook/` published the label (`OverlayAdapter::graphicsAPI` stayed process-local).
- Fix (`graphics-api-reporting.md`, "Published to the runtime"): `CaptureState::injectTarget` (PID-tagged API / rate / rate-tick), the pure reduction in `common/ipc/shared_defs_detail/target_telemetry.h`, the throttled `ce::target_telemetry::Publisher` called from `OverlayAdapter::RenderOverlay` before the show-overlay return; the engine reads it with `ReadForProcess(pid, vulkanClaim, now)`. Tests: `tests/test_target_telemetry.cpp`.
- Pending: user retest of Home on a DX11/DX12/Vulkan game (see rate fall to 0 after alt-tab pause > 2 s).

### 2026-12-13 - Explicit `capture_method=inject` without a running game & deferred staging reservation

- User session `20261213_103112` (build 0.1.7698): starting a recording with global `capture_method=inject` and no whitelisted game running kept `PseudoOverlay` stuck on `STARTING RECORDING...`, reserved an empty `capture_stage_*.mkv` on the output share, and ran system/mic/app audio capture until stopped manually (pre-live cancel).
- Fix (`recording-output-paths.md`): deferred `ReserveOutputStagingFile` from `VideoEncoder::Start()` to `VideoEncoder::OpenOutputAndWriteHeader()` (`VideoEncoderReinitTest`), and added `EvaluateInjectTargetReadiness` + `RecordingFailureCode::NoInjectTarget` / `OverlayNotificationType::NoInjectTarget` (`"No injected game active"`) in `StartRecording`, `RecordingSession`/`RecordingOwner`, and `CompleteAbortedRecordingStart` so explicit inject starts fail fast before audio/staging warm-up whenever no live capture-capable hooked process is active (including overlay-only hooks).

### 2026-12-13 - Missing DX12 overlay on AMD driver-delegated FFX (`amdxcffx64.dll`, Crimson Desert / RX 9070 XT)

- User session `20261213_073638` (build 0.1.7165, Crimson Desert DX12 on RX 9070 XT, ReShade+RTSS+Steam loaded): 17,428 presents, `overlay_enabled=1`, `overlay_reset=0 / overlay_record=0 / overlay_submit=0` for the entire session (both FSR FG ON and OFF).
- Root cause: `amd_fidelityfx_framegeneration_dx12.dll` delegated proxy swapchain creation/presentation to `DriverStore\...\amdxcffx64.dll`. `DX12_TryInstallFFXProxyPresentHook` required exact `presentModule == ffxModule` and rejected the hook 59 times. Because Crimson Desert uses no-callback FFX with zero `RegisterUiResource` calls and keeps the proxy swapchain alive while FG is OFF, the topmost route stayed `draw=0` (10,201 marker probes; ownership grant only runs from proxy prework) and `DetourPresent`'s fallback hit `g_CachedFFXUiTexture == nullptr` in both ON and suspended-OFF states; `[PRESENT ORIGIN]` also misclassified `amdxcffx64.dll` as `application`.
- Fix (`frame-generation/guardrails.md`): added `amdxcffx` to `IsFFXFrameGenerationModulePath` and `IsOfficialAMDFFXRuntimeModuleName` (negative tests for `amdxc64.dll`), added `IsDriverDelegatedFFXBackendModulePath` / `SelectPreferredFFXStackModulePath` so swapchain-create stack discovery still prefers the API loader DLL when both appear, guarded `ServicePendingRuntimeRetarget` against export-less driver backends, and updated `DX12_TryInstallFFXProxyPresentHook` (`IsFFXProxyPresentEntryInRuntime`) to hook `Present`/`Present1` and publish `presentModule` (`amdxcffx64.dll`) as the presenting FFX runtime image.
- Pending: user retest on Crimson Desert (RX 9070 XT) with FSR FG ON and OFF.

### 2026-12-13 - Elevated-host session IPC ACLs, resident Vulkan layer DX12 guard, and zero-target `VulkanLayerTargets` hygiene

- Follow-up audit of elevated portable runs (`20261212_092059`) and Vulkan/DX12 startup found three unfixed gaps:
  1. `inject` / `media` / `logger` created session shared-memory mappings and events with `NULL` `SECURITY_ATTRIBUTES` and left the elevated inject process DACL without `SYNCHRONIZE` for the user SID, risking `ERROR_ACCESS_DENIED` when a medium-IL game connects via `OpenFileMappingW` / `OpenProcess(SYNCHRONIZE)` (`e98ef076`; `process-ipc.md`, `SessionIpcSecurityTest.*`).
  2. `CheckAndInstallHooks` and `DX12Hook::Init` ignored a resident `VK_LAYER_CE_overlay` before the first `vkCreateSwapchainKHR` published `vulkanLayerClaim`, allowing speculative DX12 WARP/watchdog/Present bootstrap when a Vulkan game loaded `d3d12.dll` early (`63aa2d1f`; `dx12-injection-bootstrap.md`, `VulkanRendererPolicyTest.*`).
  3. Zero-target startups deleted `HKCU\Software\CaptureEngine\VulkanLayerTargets` in `VulkanLayerResidency(false)`, then `PopulateWhitelistCache` immediately re-wrote the 3 trace test exes under `log_level=trace` (`b205e4f8`; `dx12-injection-bootstrap.md`, `VulkanLayerTargetListTest.ZeroInjectableTargetsClearsPersistedListEvenUnderTraceLogging`).
- Pending: live hardware run with elevated CE against a medium-IL Steam/Vulkan game (e.g. Dota 2 / Longshot).

### 2026-12-13 - Web UI agent timed out on UAC-disabled / elevated-shell systems ("did not connect to its pipe in time")

- User session `20261212_154721` (build 0.1.7164, elevation service active): `elevated=true`,
  `[WebUI.Agent] launch identity: elevated tray, shell token of the same account`, then 5.004 s later
  `the agent did not connect to its pipe in time`, blocking Browse, Find games and Add a game (`refused: scan/no_agent`,
  `choose/no_agent`).
- Root cause: when UAC is disabled (`EnableLUA=0`) or the built-in Administrator runs the desktop without Admin Approval
  Mode, `explorer.exe` itself has `TokenIsElevated=1` (`TokenElevationTypeDefault`). `DuplicateShellToken()` handed that
  token to the agent, `agent_main.cpp` refused `IsProcessElevated()` unconditionally (`AgentExitCode::Elevated` = 7), and
  `AgentHost::ConnectAndAdmit` waited only on `io_event_` (never `process_`), hiding exit code 7 behind a 5 s timeout.
- Fix (`webui-agent.md`, Pipe): classified `AgentTokenElevation` (`Unelevated`, `SplitElevated`, `DefaultElevated`),
  updated `DecideAgentLaunchIdentity` and `DecideAgentElevationAllowed` (UAC split-elevated still always refused;
  same-account `DefaultElevated` matches an equally `DefaultElevated` desktop shell and uses `Own` without requiring
  `seclogon`), added `S:(ML;;NW;;;ME)` to `BuildAgentPipeSddl`, passed `LOGON_WITH_PROFILE` / `winsta0\default` /
  `CreateEnvironmentBlock` for `Shell` launches, and waited on `process_` in `ConnectAndAdmit` to surface early exit
  codes immediately (`WebUiAgentHost.*`).
- Pending: confirmation on an affected UAC-disabled / built-in Administrator user system.

### 2026-12-12 - Dota 2 Vulkan SDR overlay colors washed out on `_SRGB` swapchains

- Session `20261212_130144`: `vulkan_layer.log` showed `Render pass format=43` (`VK_FORMAT_R8G8B8A8_SRGB`) with
  `encoding=SDR-G22-P709`. Because `hdrMode=0` wrote sRGB vertex colors verbatim to an `_SRGB` attachment, hardware
  linear-to-sRGB OETF double-gamma-encoded every label (GPU/CPU/RAM/VRAM washed out toward white).
- Fix (`overlay-rendering.md`): added `kOverlayModeSdrSrgbTarget = 3` in `presentation_color.h` + `IsVulkanSrgbFormat` /
  `IsDxgiSrgbFormat`, linearized in both Vulkan SPIR-V and DirectX HLSL overlay shaders when `hdrMode > 2.5` (zero extra
  passes/copies), inspected bound RTV desc format in `dx11_hook_overlay.cpp`, and saved/disabled/restored
  `GL_FRAMEBUFFER_SRGB` on GL 3.0+ in `gl_overlay_state_policy.h`. Verified with unit tests and real WARP D3D11 sRGB
  pixel readback (`DX11OverlayBackendTest.SrgbRenderTargetModePreservesSrgbOverlayColors`).
- Pending: live Dota 2 Vulkan visual confirmation.

### 2026-12-12 - Vulkan HDR game showed "DX12" and saved washed-out screenshots (late attach)

- Session 20261212_092059: the game was added while running, so CE injected 65 s late and the Vulkan layer never
  loaded. The DX12 hook took NVIDIA's DXGI transport (`module=nvoglv64.dll`); its HDR10 colour space was set before
  the attach (`tracked=0`), so the screenshot was one SDR PNG. The normal start path (layer resident) is unchanged.
- Fixes (`dx12-injection-bootstrap.md`, `screenshots.md`): driver-transport detection by ICD exports keeps CE's
  pacing/latency/buffer overrides off it and labels "Vulkan (via DXGI)"; unknown vs default colour space with a WGC
  retake on HDR displays; Games add `running` + restart hint; `[Scan] Late attach` warning; d3d12 log wording.
- Pending: live late attach on an HDR Vulkan title; a Dota 2 Vulkan session log.

### 2026-12-12 - Finished recording kept its capture_stage_ name (rename error 32)

- Session 20261212_100830: `output_renamed_to_staging error=32`. Our handles were closed; the thumbnail cache showed a
  Web UI thumbnail of the staging file (pre-trailer size) at 10:09:01.300 against the rename at .283 - Home re-lists
  recents on every recording event.
- Three fixes (`recording-output-paths.md`, `webui-library.md`): FFmpeg patch 0008 (file opens share delete); the
  reservation holds DELETE and renames/deletes through its own handle, writers use `kWriterShareMode`, PNG via memory
  stream; the web UI marks staging files `inProgress` and refuses to picture, probe or play them while writing.
- Pending: a hardware recording stopped from Home, a replay save, PNG/AVIF screenshots, audio-only.

### 2026-12-12 - Games: profile delete always refused; Strange Brigade's DX12 build not found

- Delete said "[Profile.Strange Brigade] process/window_title='' is invalid": `ce_settings_remove_section` left the empty
  header, an invalid profile, so the commit check refused every delete. Now the section goes (`configuration.md`,
  settings introspection API).
- Discovery offered only `StrangeBrigade_Vulkan.exe`: the three programs tie on the name rule. Builds beside the chosen
  one are now listed as variants (`webui-agent.md`, the executable ranking).
- "Adding sometimes fails silently": no evidence. Session 20261212_091918 has one add (succeeded); 20261212_090406 has two
  Browse dialogs answered ERROR_CANCELLED by Windows. Every add outcome and refusal is logged, and the page turns every
  failed request into a visible message.
- Pending: delete, both Strange Brigade entries and adding the DX12 one on hardware.

### 2026-12-12 - Elevated tray refused its own desktop-user agent (portable build)

- User report (portable, no elevation service): "desktop-user agent could not be started ... the desktop shell did not
  name the desktop user", Browse opened nothing, Find games empty, Library empty. Root cause: `ResolveAgentUserSids`
  left the desktop SID empty both for an unreadable shell and for a shell of the *same* account, and an elevated tray
  refused on empty - i.e. in the ordinary UAC split-token case. Now `DecideAgentLaunchIdentity` (`webui-agent.md`, Pipe).
- VALIDATED 2026-12-12 on portable 0.1.7683: "launch identity: elevated tray, shell token of the same account", agent
  started, admitted and replaced on a root change; Browse, discovery and Library worked for the user.
