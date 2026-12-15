# llm-wiki Log

### 2026-12-15 - Overlay gone for 1.2 s and 0.5 s while Talos started with DLSS FG

- Session `20261215_154927` (build 0.1.7733, Talos PID 400, Steam overlay + OptiScaler as `WINMM.dll`, DLSS-G 4x): after
  PostSL had drawn outputs 31-37, present 38 (after a 439 ms gap) carried no overlay and stayed on screen for 1207 ms;
  39 was drawn on DLSS-G's worker thread; then 63 presents on the title's thread had none until 500 ms after the second
  gap. Evidence: `overlay_us=0` in `perf_metrics` rows 32-94, `PostSL warmup stall service could not run`, next PostSL
  submit (#9) 511 ms after #8. The launch before it (PID 8692) had no gap while PostSL settled and lost nothing.
- Root cause: `ShouldTreatStreamlinePresentAsSyntheticReentrant` exempts a Streamline present on the monitored thread for
  500 ms after a Present gap above 250 ms inside the startup window, as a top-level bootstrap candidate. The candidate
  route refuses a confirmed PostSL, the standalone route waits for the end of settling (9 confirmed frames), and the normal
  route skips its draw because PostSL is confirmed: no route drew. The exemption now ends with PostSL's confirmation.
- **The coverage ledger hid it** (`uncovered=0`): every undrawn Streamline present inherited coverage. With PostSL
  confirmed and no official UI tag coverage there is no drawn frame to inherit from, so such a present now counts as
  uncovered (`gate=postsl-owned-output-undrawn`, `ShouldInheritFGComposedCoverage`).
- Coverage: `FlowDLSS.LoadingGapsWhilePostSLSettlesKeepTheOverlayOnEveryOutput` (before: 111 of 402 outputs drawn),
  `DXGISharedTest.EveryConfirmedPostSLStreamlinePresentHasADrawingRouteAfterALargeGap`, `OverlayCoverageInheritanceTest`.
  All 308 flow scenarios pass with the stricter ledger. Hardware: Talos session `20261215_163530` (0.1.7734) drew every
  present (2701 rows, no uncovered line), but its 455/887 ms gaps came after PostSL had settled, so the fixed case itself
  (a gap above 250 ms within PostSL's first 8 confirmed frames) has not recurred on hardware yet.

### 2026-12-15 - Review follow-ups to the day's commits

- **Vulkan live font reload raced the frames in flight** (found by review of `cfd47cc7`, no crash session):
  `VulkanBackend::UpdateFontTexture` idled the backend's `queue` (the layer's reserved queue), updated the one descriptor
  set and destroyed the old image, while `RenderOverlay` submits on the present queue whenever it has graphics. Each
  atlas now owns its image, view, pool and set (`custom_overlay_vk_font.cpp`), and a replaced one goes to
  `RetiredFontAtlases` (`hook/overlay/retired_font_atlases.h`): it is released when the upload slots whose newest draw
  sampled it are taken again, the proof the vertex ring already relies on. `tests/test_vulkan_font_reload.cpp` drives
  the real backend with a fake dispatch table; the `VulkanBackend` stub in `test_stubs.cpp` is gone. The hook DLL also
  compiles `hook/overlay/custom_overlay_vk*.cpp` but not the layer, so the backend may not call layer functions: the
  locked submit reaches it as `DeviceDispatch::submitSerialized`.
- **DX12 live font reloads kept every replaced atlas until shutdown:** both backends now use `RetiredFontAtlases` too. A
  slot counts as finished when it is reused, or when its own fence guard or inline marker proves it
  (`IsOverlayUploadSlotProvedFinished`; a zero guard allows reuse but proves nothing). The CPU atlas cache keeps the
  four last used entries. `FlowFontReload.*` checks on WARP that every reload is followed by a release and no present
  loses the overlay; WARP cannot show a release that is too early.
- **A truncated stack walk could hide the overlay** (found by review of `73762ca4`, no session): below a foreign chain,
  "no originator found" tagged the swapchain as the overlay's helper even when the walk had stopped inside the overlay.
  The tag now needs a walk that reached the thread start (`IsOverlaysOwnSwapchainCreate`).
- **Settings page ignored a legacy `font_size`:** the snapshot's effective `Overlay.scale` now carries the loader's size
  when the file has `font_size` and no `scale` (`ShowLegacyOverlaySizeAsScale`, `settings_introspection.cpp`).
- **Hotkey tracker could hold a modifier down for good** (found by review of `71ff4d71`, no session): a tracker that only
  counts events misses releases on the secure desktop (Win+L, Ctrl+Alt+Del, UAC). `SyncWithSystem` now takes the
  asynchronous state before each event, which is correct for every earlier event CE did not consume; only modifiers in
  the capture's `consumedDown` table keep the tracker's answer. The end of a capture no longer prunes that table by
  `GetAsyncKeyState` (it reported every consumed key as up and leaked the modifier's release to the application); an
  entry now ends with its release or with a later press the application receives.

### 2026-12-15 - Web UI hotkey capture dropped Ctrl/Alt/Shift/Win modifiers

- Session `20261215_143238` (build 0.1.7730): `[Hotkey] capture ended request=1 status=ok combo="4"` after a Web UI
  capture of a Ctrl+digit chord; the recorded chord carried no modifiers, so Ctrl+7, Alt+3, Ctrl+Shift+U, AltGr+5 and
  similar combinations could not be assigned from the Settings page.
- Root cause: `runtime/desktop/hotkey_input_hook.cpp` read modifier state with `GetAsyncKeyState` inside the
  `WH_KEYBOARD_LL` callback. Windows calls that callback before updating the asynchronous key state, and the capture
  consumes the modifier press, so the modifier never reaches that state. A local probe confirmed that after a hook
  consumed LCtrl, `GetAsyncKeyState(VK_CONTROL)` was 0 at the next key while the hook-observed state had Ctrl down.
  AltGr is delivered by Windows as left Ctrl + right Alt.
- Fix: `HotkeyModifierTracker` (`common/overlay/hotkey_matcher.h`) is seeded from the physical state once when
  the hook thread starts and follows every key down/up the hook sees, tracking both sides of Ctrl/Shift/Alt/Win. Both
  `ObserveHotkeyCaptureKey` and `HotkeyMatcher::Observe` receive that state instead of reading the async table.
- Coverage: `HotkeyModifierTrackerTest.FollowsEachModifierSideAndKeepsOtherKeysOut`,
  `HotkeyCaptureTest.TheCapturedChordKeepsModifiersTheCaptureConsumed`,
  `HotkeyCaptureTest.AnAltGrChordIsTheCtrlAltCombinationWindowsDelivers`,
  `HotkeyCaptureTest.AModifierConsumedByACaptureStillMatchesTheNextHotkey`, and the hook-source wiring check. An
  isolated probe also confirmed `RegisterHotKey` requires the exact modifier set and fires for a Ctrl+Alt registration
  pressed as Ctrl+right Alt (the AltGr shape). Manual Web UI verification by the user pending.

### 2026-12-15 - Injected overlay invisible at startup with all FG off under a ReShade `dxgi.dll` proxy (`dx12_fg_switch_test`)

- Session `20261215_130720` (build 0.1.7729, `dx12_fg_switch_test.exe`, ReShade 6.8.0.2158 as `installed/testapp/dxgi.dll`,
  all FG off): the game's first native swapchain and the native swapchain recreated when DLSS FG turned off both reached
  CE with ReShade as the immediate `CreateSwapChainForHwnd` caller (`Overlay chain ownership sc=... helper=1 tagged=0
  startup=0 action=bypass-helper`), because ReShade hooks the system factory's vtable slot above CE's interception. CE
  skipped every Present on them, so the overlay stayed invisible until DLSS FG or FSR FG recreated the swapchain; the
  FSR -> off path only remained visible through the FSR-suspend route, while the DLSS -> off native recreation lost it.
- Root cause: creation-identity classification trusted the immediate caller (`ShouldTreatCreateSwapchainCallerAsThirdPartyOverlay`)
  and only the below-chain path recovered the stack originator. Fix (`dx12_hook_swapchain_create_below_chain.cpp`,
  `dx12_hook_swapchain_create.cpp`, `dx12_factory_slot_policy.h`): a shared stack originator is computed with
  system-directory modules (`kernel32`/CRT/`user32` scaffolding) excluded; an overlay caller with a non-overlay originator
  is promoted to that originator (the overlay is a proxy for the application/runtime create), while no originator leaves
  the swapchain as an overlay helper. Applies to the inline, deep-hook, global `CreateSwapChain` and global
  `CreateSwapChainForHwnd` paths before descriptor overrides, queue capture and runtime classification.
- Verified with new flow coverage: `FlowPresentChainOverlays.ReShadeFactoryHookAboveCeKeepsTheGamesOwnCreateAdmitted`
  (fails without the promotion: `coverage.draws` 0 vs 2) and
  `FlowSwitch.NativeStartedAndReturnedUnderReShadesFactoryHookKeepsEveryPresent` (native start, DLSS FG, FSR FG, native
  returns; `ExpectEveryPresentCoveredOnce` clean). Existing ReShade/launcher switch and present-chain flow scenarios
  passed; unit coverage: `Dx12FactorySlotPolicyTest.SystemDirectoryModulesAreScaffoldingNotCreateOriginators`.
  Hardware retest by user pending.

### 2026-12-15 - DLSS FG could not be enabled with a stale/missing DLL override path (`dx12_fg_switch_test`)

- Session `20261215_122928`: `dx12_fg_switch_test.exe` launched via Steam (Steam overlay + ReShade `dxgi.dll`) with
  the inject overlay active could not switch to DLSS FG; the app log said `DLSS init on demand ... state=0` /
  `Cannot switch to DLSS FG: Streamline DLSS-G was not initialized`, Streamline logged
  `slValidateFeatureContext 'kFeatureDLSS_G' context is missing`, and NGX logged
  `nvLoadSignedLibraryW() failed on snippet '...\testapp/nvngx_dlssg.dll' missing or corrupted` before
  `NGX indicates DLSS-G is not available`. Root cause: the global `[DLSS] dlss_fg_dll_path` pointed at a folder without
  `nvngx_dlssg.dll`; CE's loader redirect sent the snippet load there and the LoadLibrary hooks returned that failed load
  instead of trying the caller's path. The app's own `nvngx_dlssg.dll` is loadable and DLSS FG works without CE.
- Fix (`main_redirect.cpp`, `main_loadlibrary.cpp`, `graphics-overrides-and-frame-pacing.md`): every configured DLL
  override target is now existence-checked with one log line per distinct missing path and a fallback to the caller's load
  path; all four LoadLibrary fronts also retry the caller's request when a redirected load fails (`LdrLoadDll` already
  did), logging the fallback. Verified by `FlowLoaderBootstrap.MissingSnippetOverrideFallsBackToTheCallersLoad` and
  `FlowLoaderBootstrap.UnloadableSnippetOverrideFallsBackToTheCallersLoad`.
- VALIDATED 2026-12-15 in session `20261215_130116` (build 0.1.7729, same Steam + ReShade + inject overlay setup):
  `hook_debug.log` has the single `nvngx_dlssg.dll not found at configured override path ... falling back to the default
  load path` line, NGX loads the test app's `nvngx_dlssg.dll` (310.6.0), DLSS FG initializes and stays active
  (`slDLSSGSetOptions ... eOk`, `Mode now DLSS FG` x3, `slDLSSGGetState ... genFrames=1/2`), FSR FG and DLSS FG switch
  in both directions, `[OVERLAY COVERAGE] FG transition edge ... uncovered=0 longestStreak=0`, the verbose handoff
  windows all show `covered=1` with no uncovered streak, the process exits 0 with no dump. A single teardown-present
  ledger line (`unaccounted=1`) at process exit is benign.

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
