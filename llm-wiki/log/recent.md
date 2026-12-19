# llm-wiki Log

### 2026-12-19 - User report: VBR 10% above its limit, scaling settings shown at the native size

- Scaling rows are hidden while they do nothing (`webui-settings-fields.md`); 0 is accepted and explained as maximum bitrate.
- Overshoot: rate control unchanged until the cause is known. The log now states achieved against target bitrate; candidate
  causes in `nvenc-encoding.md`, "Achieved bitrate and overshoot". Waiting for the user's log.

### 2026-12-18 - Review of the day's commits: what was real, what was not

- Another agent reviewed `1872e1e3..ed15e10b` by reading. Real and fixed: a program on an output that delivers a packet after
  the others was never matched; the default output and its name were measured at the same time; a log writer could be
  destroyed under a crashing thread; failed measurements were never repeated; reference captures ran on after some stops;
  learned clock drift survived a device change; a stream dropped a game on an unrecorded output; several Web UI races.
- Not changed: the epoch offset of a renewed stream (reporting the number the stream had before is its purpose), one log
  line in 2^32 that goes to the file directly, lines above 4 KB from a game's thread, a notice replacing another notice.
- New: outputs that change during a recording are followed. Microphone delays stay as they are, reasons in
  `multi-audio-capture.md`.

### 2026-12-18 - First recordings with the new audio engine: clean logs, three older sync faults in the files

- Session `20261218_140856` (0.1.7751, four inject recordings of Heroes of the Storm, one DXGI duplication of Fortnite, 1 to 18
  min): no losses, every track exactly as long as the video, and the user found nothing. Comparing the two audio tracks in the
  files still showed the game's track drifting by 27 ppm, which recordings of older builds have too. Lesson: counters and time
  stamps cannot prove sync; compare tracks in the file (both contain the game's sound).
- Fixed in 6b635225 to 7d1616b0: the program's stream is timed against its output (`multi-audio-capture.md`), pictures after a
  stall are chosen for their slot and reservoirs thin evenly (`cfr-capture-sync.md`), logs are written in the background
  (`regression-testing-and-logging.md`), a program takes its own output's delay.
- Older issues met on the way, also fixed: the drift lane left every device a steady offset (0.28 ms at 28 ppm) and the
  resampler's 16 held samples another 0.33 ms; a game's render thread wrote long and important log lines to the file itself
  (4c3849b0); 230 s of the unit suite were idle waits of the telemetry fixture.
- Next hardware run: one recording of 15 minutes or more with a game track. `[ProgramAudio]` names the delay; two tracks must
  stay within about 1 ms of each other.

### 2026-12-18 - Several sound devices at once: engine, page and warnings

- Audit and full implementation, f1088b86 to 6e569fb3. The engine now runs in tests against simulated sound cards that emit a
  time code; that exposed what reading had missed, a pull-side "drift" lane that sped sound up whenever the picture trailed.
- One recorder per endpoint and track, delay per output, device picker by the recorder's rules, track titles, live warnings
  (API 2.4) and the connected-devices card. Current state and rejected ideas: `multi-audio-capture.md`, "Current model".
- No hardware run with several devices yet, and the microphone test never met a real microphone.

### 2026-12-17 - Web UI: nobody has to guess how to spell a setting

- User report: is `125` or `125Mbps`, `16` or `16-bit` right? Some guesses were silently misread (125 bits per second,
  24-bit). Numbers now carry their unit, words are picked, Custom opens a field, and a wrong edit keeps Apply off.
- Rules, sources, traps and tests: `webui-settings-fields.md`. Verified in the headless browser suite only.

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
