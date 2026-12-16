# llm-wiki Log

### 2026-12-16 - Spiky display graph with MFG on a Radeon is real flip bunching, not a CE timing fault

- `dargo4`/`dargo5` (RX 9070 XT, 240 Hz, OptiScaler + DLSS Enabler): flat with V-Sync on, spiky with it off at the same frame
  rate, while presents stay even. No AMD FSR swapchain is involved. No code changed. Numbers, mechanism and the open CE-closed
  check: `dxgi-late-overlay-injection.md` (Round 3).

### 2026-12-16 - Alan Wake 2 + OptiScaler crash blamed on the FPS limiter is the focus-return crash from `dargo4`

- Session `dargo5` (0.1.7168): same `sl.dlss_g+0x3f429` null read as `dargo4`, where the limiter was off throughout. It follows the
  DLSS-G OFF/ON pair on alt-tab return in 2x/4x MFG (Enabler re-creating its FFX context); 3x returns survived. No CE code changed.
  Evidence, the CE-side checks and the open CE-closed test: `dxgi-late-overlay-injection.md` (Round 3). CE PDBs for 0.1.7168 were
  not matched; no CE frame is in the faulting stack.
- Follow-up the same day: the gaps this analysis hit are closed (fault time and call chain saved when the fault is raised, last
  Streamline tag calls in the FG trace, process id in pre-termination dump names). See `debug-tools.md`. Not yet seen in a game.

### 2026-12-15 - Stable release 0.1.7168 (55 min 12 s, six assets attested)

- Run `49608610637` on `b071a033`, dispatched with `python tools/stable_release.py dispatch --yes` once the
  preflight below was green. Every step passed on the first attempt: sync, toolchain junctions, FFmpeg retire,
  resolve version (0.1.7168), preflight, the clean verify gate (unit suite green, 310/310 flow scenarios with the
  full-frame post-process pass in 403 s), attest, publish, summary. Six assets; `gh attestation verify` accepts
  `captureengine-setup-0.1.7168.exe`.
- The preflight needed two rounds before it dispatched: the size-ratchet splits below, then the cold-lint findings
  in units the clang-tidy cache had never covered (see `stable-release.md`, invariants). Both rounds re-ran the
  full local gate, so the state that shipped was tested, not assumed.
- Changelog promoted to `## v0.1.7168` and committed via a PR, as the procedure prescribes.

### 2026-12-15 - Three units split at the size ceiling (stable-release preflight)

- `python tools/stable_release.py dispatch` failed its preflight on `size_ratchets` (and the same check repeated as
  `clang_tidy_ratchet`) for three files that grew past 800 lines without an accepted baseline entry:
  `llm-wiki/dx12-overlay-third-party-coexistence.md` (825), `testapp/vulkan_fg_switch_wsi.cpp` (806) and
  `tests/test_streamline_runtime_policy_part2.cpp` (804). Contents moved unchanged: part2 -> `tests/test_streamline_runtime_policy_part3.cpp`
  (the slDLSSGState struct-version group; 727 + 84 lines), the swapchain unit -> `testapp/vulkan_fg_switch_wsi_present.cpp`
  (the FidelityFX present path with its provider fault filter; 703 + 104), and the coexistence page ->
  `llm-wiki/steam-overlay-bypass.md` (the non-SL Steam bypass record; 473 + 366).
- Follow-ups the split required: `VulkanFgBuildPolicyTest.AsyncPresentUsesValidQueueAndPerImageSemaphoreOwnership` read
  the present path from the swapchain unit and now reads both files, and the new test app unit is registered in
  `tools/build/build_testapps.py` between the swapchain and the renderer unit.
- **Intermittent, not a regression:**
  `FlowDLSSUnloadOrder.GTAOrderLetsStreamlineDispatchTheDestroyBeforeTheReplacementChain` failed once in an unfiltered
  gate (8 scenarios at a time) with three D3D12 debug-layer ERRORs: id=907 x2 (`ExecuteCommandLists ... may only be
  executed on the command queue associated with that buffer`; buffer queue `FlowGame_GameQueue`, attempted
  `FakeDLSSG_PresentQueue`, `ceSubmission=post-process insideECL=1`) and id=232 x1. The same scenario passed 6/6
  standalone runs and in the next full gate (310/310). Reproduce by hand with a clean log directory: the runner
  rmtree's `build/flow_tests/logs/<Suite.Test>` first, and a stale `hook_debug.log` fails the `[SL UNLOAD ORDER]
  forwarded` count assertion for the wrong reason.

### 2026-12-15 - DLSS MFG 5x shown as 4x and 6x as 2x

- Session `20261215_164927` (build 0.1.7734, W3, `nvngx_dlssg` 310.9.16): the game requested 3, 4 and 5 generated frames
  (`slDLSSGSetOptions generated=4->4`, `5->5`, `capabilityMax=5`) and the driver presented matching batches
  (`SetFlipConfig numFramesPerBatch=5`, `6`), while CE published 4x and 2x.
- Root cause: every place that read the live factor had its own upper limit of 4x (3 generated frames). Streamline's
  request fell back to the 2x default, and the NGX evaluation's count was dropped as "no evidence". 5x then read 4x because
  NGX's parameter object still held the previous activation's count (3) at `CreateFeature`; at 6x it held 4, also out of
  range, so the default 2x stayed. **The count read at creation can be the previous activation's; the first evaluation
  corrects it.**
- Fix: `kMaxDLSSFGMultiplier` (6) and `NormalizeDLSSFGFactor` in `dlss_frame_generation_policy.h` bound every factor: NGX,
  Streamline, `FGCompatibility`, the limiter's groups/cadence/driver target, the final-output clock and the Vulkan layer. An
  unsupported count now logs `NVNGX FG: ignoring DLSSG.MultiFrameCount=`.
- **`dlss_fg_factor` takes 5x and 6x too** (user: no difference to 2x-4x). Only Streamline's options were limited to what
  the runtime supports; NGX evaluations got the configured count regardless, so a forced 6x on a 4x runtime would have told
  each evaluation the wrong group length. `hook/ngx/dlssg_capability.h` holds the runtime's own limit
  (`DLSSG.MultiFrameCountMax`, `numFramesToGenerateMax`) and the NGX and Remix routes stop there
  (`FlowNGX.AForcedFactorStopsAtTheRuntimesLimit`; log `configured Nx is above what this GPU and runtime support`).
- Coverage: `FlowNGX.FiveAndSixTimesFactorsArePublishedThroughTheMenuSwitch` (before: 5x published as 4x) plus the policy
  tests; the fake `sl.dlss_g` reports `numFramesToGenerateMax=5` like the shipped one. No hardware run yet.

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
- Containment (`testapp/vulkan_fg_switch_wsi_present.cpp`, split out of `testapp/vulkan_fg_switch_wsi.cpp`): FidelityFX-owned present runs under `__try`/`__except` with a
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
