# llm-wiki Log

### 2026-12-04 - The FPS limiter's Apply is a coordinator over phase headers

- `hook/pacing/fps_limiter_detail/apply.h` held one `FpsLimiter::Apply` definition of 823 lines, a new violation of
  the 800-line ceiling. It now keeps `ReleaseForecastScope`, the runtime-input pass and the phase order; every phase
  is an `inline` member definition, and every line and comment moved unchanged, in the original statement order.
- `apply_phases.h` holds the plain-data hand-offs (`ApplyPhaseOutcome`, `ApplyFrame`, `ApplyPacingPlan`,
  `ApplyModePlan`); `apply_prepare.h` the entry and config snapshot plus the inactive reset; `apply_admission.h` the
  FG-aware target adjustment, the group cadence grid, the admission epoch and ordinal, output-group classification,
  the strict-grid gate and the duplicate windows; `apply_mode.h` mode resolution (AUTO fallback and validation), the
  transition log and cadence reset, and the API-native hand-off.
- `apply_reflex.h` holds the Reflex phase (device supply, target, game-Sleep warmup, the handoff decision,
  post-present arming, the CE-owned Sleep fallback, the timer-fallback diagnostics), `apply_timer_cadence.h` the
  timer cadence tail (active duplicate guard, `RunLocalCadence`, front-loaded release arming, forecast settle).
- Each phase's state lives with it, inline because `Apply()` is the per-frame present path: no call boundary is
  added to the present entry. Verification had not run when this was written.

### 2026-12-04 - Web UI: the first browser run, and the handoff

- A user ran the page: footer in the middle of the window, "0 B" free space, "Capture services starting" forever,
  and every page but Home a placeholder. Nobody had rendered the page; plan item 11 (browser E2E) had been listed
  as remaining instead of built. Built it (fixture in `unit_tests.exe`, CDP test); it reproduced both layout and
  zero bugs before the fixes. Health now reads helpers plus setup status; unbuilt pages say so and offer the
  settings file. Only Slice 1A of seven plan parts exists; handoff state is in `webui.md` "Not implemented yet".

### 2026-12-04 - Web UI Slice 1A audited against webui-plan.md

- Item by item (table in `webui.md` "Slice 1A against the plan"): 1-7 and 10 match, incl. section 9's tokens and
  breakpoints; 8 (API 2.3 telemetry/target) and 11 (fixture server + browser E2E) not built; 9 partial.
- Found and fixed with tests: a page that stopped reading past 256 KiB was dropped by the hub but its socket stayed
  open, so a resumed page got the backlog and then silence (frozen state, no reconnect, a slot held);
  `frontend/app/log_change_gate.h` had no test or user and lost the folded count on a change; section 11's SSE minute
  summary, dropped-client line and prefs read/write failure lines were missing; `PublishToast` had no caller (the
  tray's replay/recovery notices now reach the page through `frontend/app/runtime_notice`).

### 2026-12-04 - Web UI Slice 1A built, then reviewed and fixed

- Built in commit order c2ff7533..b5014c5e (see `webui.md`): wake + launch matrix, `[UI]` keys, HTTP/JSON parsers with
  fuzz harnesses, auth/gate, server, assets, Home page, tray wiring. b5014c5e was committed after the last gate.
- Review findings, each fixed with a regression test: (1) `/auth` skipped the Host/Origin gate the plan promised
  (rebinding page could trade a leaked link for a cookie); (2) the router dropped an `Unavailable` command's reason,
  so the elevated-launch refusal never reached the page; (3) `/events` upgraded HEAD/POST too; (4) fixed 200 ms poll
  sampled status against the pre-wait time: 2.5 Hz, not 4 Hz, and five wakeups a second while idle; (5) with 32
  connections the listener stayed in the poll set and the loop spun a core; (6) blocked writes waited for the next
  timeout; (7) a closing connection parsed and answered a second request behind `Connection: close`; (8) the idle
  close and the tray's link raced (dead link on a click at the 60 s mark); (9) `PublishEvent`/`PublishToast` wrote the
  loop's state from the caller's thread; (10) identical status documents went out 4x a second; (11) a hub client was
  pinged at once (ping counted from 0); (12) a tab left open after the tray exited said "Reconnecting" forever.
- Design now: deadline-driven `WSAPoll` with a self-connected UDP wake socket, accept/write interest per tick, one
  lifecycle lock for link-vs-close plus a bounded event inbox; page probes `api/v1/session` on a stream error.
- Verified: `WebUi*` unit tests (incl. real-socket transport tests for wake and interest), asset lint, Node harness
  for `api.js` (not committed: no JS test infrastructure; plan item 11's E2E should cover it). No browser run.

### 2026-12-03 - CE's overlay on the clean pre-third-party copy for Vulkan, D3D9, D3D8 and OpenGL

- Request: with `capture_include_third_party_overlays=false` keep CE's overlay in the recording/screenshot on every API,
  GPU only, no CPU composite. D3D12/11/10 draw onto the capture slot (mirror); the rest cannot, so each holds one GPU copy.
- Vulkan (48e769ed): slots are D3D11/encoder-shared, TRANSFER-only, UNORM-normalized, while the overlay render pass and
  pipeline are swapchain-format, so a holder image of the swapchain's format is copied at the overlay's submit, CE's
  overlay pass draws onto it in the same command buffer (`VulkanBackend` mirror: end pass, begin the holder's), and the
  present reads it. Only when the submit queue is the swapchain's present queue and graphics-capable (`PlanHold`): one
  queue orders copy -> overlay -> reads and the next frame's copy, with no CPU wait. Fence-only submit covers the slot.
- D3D9 (2d793e1a): topology A (overlay hooks Present above CE, begins its scene first) copied at BeginScene before CE's
  overlay existed. Now the snapshot surface is held (`PlanBeginSceneHold`; empty when the game's EndScene already drew
  CE's overlay), mirrored in DrawDX9Overlay, read at the Present site or, in nested-EndScene mode, after CE's overlay in
  that nested scene. Also fixed: a cadence-skipped frame at BeginScene was not settled, so the Present site asked again
  and could record the back buffer RTSS had drawn into.
- D3D8 (56b4c48a): CopyRects back buffer -> render-target holder at the overlay's BeginScene, DX8Backend mirror (no depth
  buffer bound for it), Present publishes the holder (`PlanPresentCapture(..., heldForCeOverlay)` -> `useHeldCopy`). The
  capture readback itself stays CPU (sysmem CopyRects), as before.
- OpenGL (7fd8fc9f): blit into a per-context held FBO at the overlay's first GL call (bindings, unpack buffer and scissor
  restored), OpenGLBackend mirrors both draw paths, the swap reads it with `OpenGLCapture::Source{cadenceDecided}`;
  forgotten on wglDeleteContext; a held screenshot never read is completed as failed.
- Verified: unit tests only (`VulkanHeldCleanFrame.*`, `Dx9PreThirdPartyCaptureTest.*`, `Dx8PreThirdPartyCaptureTest.*`,
  `OpenGLPreThirdPartyCaptureTest.*`), syntax checks, closing gate. No hardware run; no flow test (flow host is D3D12).
  DirectDraw unchanged (CPU capture; exclusion still wins over CE's overlay there).
- Gate findings, fixed: (1) `MirrorTargets` stored `uintptr_t`, truncating 64-bit `VkFramebuffer` in x86 (fb4f5d6f:
  64-bit storage, `AddHandle`/`HandleAt`); (2) the x64 hook's TLS template hit 16416 > 16384 bytes
  (`tools/verify_pe_hardening.py`) from ~40 bytes of new `thread_local` markers - it had only ~16 bytes headroom, so
  new per-frame state goes into module state keyed by thread id, not TLS (f0cec658); (3) `%p` with a Vulkan
  non-dispatchable handle shifts later varargs on x86: use `LayerLogHandle` + `0x%llx` (55c2b08e; ~20 older sites in
  untouched files still warn). Gate 0.1.7582 passed (flow + unit tests, package).

### 2026-12-03 - CE's overlay gone after RTSS injected into a running D3D12 game

- Evidence: Strange Brigade DX12 + Steam on 0.1.7577 (`20261203_000959`), RTSS loaded at 00:11:03. From then on
  `[OVERLAY VISIBILITY] INTERRUPTED/UNPROVEN ... gate=zero-ecl-skip`, `FG-composed inheritance refused` (2000+), and
  ~22k `Ignoring command-list count from third-party overlay caller RTSSHooks64.dll` on the game's queue - from the
  game's render thread and a worker thread on a second queue, i.e. the game's own submissions. The queue slot still held
  D3D12Core's method with CE's inline patch intact (`liveEntry=...9820`, `overlay-owned`).
- Root cause: RTSS (Detours-style, follows entry jumps) hooks the code behind CE's entry patch, so CE's detour sees RTSS
  as the immediate caller of every submission. `IsOverlayOwnedEclSubmission` trusted "overlay caller + CE owns the
  entry" as proof of the overlay's own work; the frame count stayed 0 and `ShouldSkipProcessFrameForZeroECLPresent`
  skipped every Present. Checking CE's own code bytes would not work: RTSS also restore-calls-repatches some hooks.
- VALIDATED 0.1.7579 (`20261203_004645`): RTSS late inject logs `forwarding the application's lists`, no `zero-ecl-skip`;
  the excluded recording kept 120/120 unique ticks at a 183 fps source (d055009b validated too).
- dafeec80: `ApplicationCommandListCache` (lock-free direct-mapped, 4096 slots, in `TrackingState`) remembers lists
  created by non-overlay callers; a batch holding one is the application's forward (`batchHoldsApplicationList`), for
  the ECL count and the third-party capture trigger. Not cleared by `ClearAll` (a resize keeps the game's lists).
  `FlowThirdPartyCapture.AnOverlayForwardingTheGamesSubmissions...` (stand-in `CEFakeOverlay_ForwardExecuteCommandLists`,
  `FlowGame::SubmitThrough`): CE drew 0/24 before, 24/24 after. ReShade's queue proxy had the same misreading on the
  game's first submissions: `AStartupOverlayModuleDoesNotDelayTheFirstDrawOnTheGamesSwapchain` now expects a draw on
  the first Present.

### 2026-12-03 - Excluded D3D12 recording lost two thirds of its frames at 190 fps (cadence asked twice)

- Evidence: Strange Brigade DX12 + RTSS + Steam on 0.1.7576 (`20261202_152459`). Recording 1 (exclusion active): game
  ~190 fps, but `[Inject Perf] Input` ~60/s, `DupStreak` up to 17 ticks (~140 ms frozen), `PubToIngest` ~3.5 ms.
  Recording 2 (Present-site copies, CSV `capture_us` on every row): 183/183 frames. Hook log: `Pacing capture skip`
  with `until=7..220us`, i.e. 1.6-1.8 ms after the previous charge (minSpacing 1823 us at capture 120 fps).
- Root cause: the clean copy (`MaybeCaptureBeforeThirdPartyOverlayECL`) asks the default cadence gate at the OSD's
  submit; `InitOverlaySyncAndFocusHold` (stage4) asked it again at CE's Present. RTSS spends ~3.5 ms between the two,
  past minSpacing, so the Present-site call re-charged the gate, and the next frame's clean copy (5.2 - 3.5 ms later) was
  skipped. At 140 fps (0.1.7575 validation) the gap stayed above minSpacing, which is why it looked fine.
- d055009b: stage4 no longer asks the gate when `thirdPartyFrameState.preThirdPartyVideoCaptured`. D3D11 (own
  `s_preOverlayGate`), D3D9, Vulkan Present sites already skipped the question for a settled frame.
  `FlowThirdPartyCapture.ASlowOsdStillLeavesEveryFrameInTheRecording` (stand-in `CEFakeOverlay_SetOsdCost` 5500 us of a
  6944 us frame): 1/24 frames before, 24/24 after.
- Vulkan CE-overlay-on-clean-copy assessed, not started: slot images are `TRANSFER_SRC|DST` only, normalized to UNORM, and
  the overlay render pass/pipeline use the swapchain format - needs render-target slots (D3D11 interop textures too), a
  slot-format pipeline variant and a held publication. D3D9/D3D8/OpenGL still need a GPU snapshot target.

### 2026-12-02 - CE's overlay on clean copies beyond D3D12 video; FG routes now exclude third-party overlays

- Ask (after the 0.1.7575 validation): screenshots and the other APIs too; must work with Streamline off, DLSS FG, FSR FG,
  XeFG; no performance overhead; no stutter. A CPU composite of CE's overlay into screenshot pixels was started and
  dropped on the user's word ("everything should stay on gpu").
- 64b8ee3b: `RendererBackend::SetMirrorRenderTargets` (D3D12 DescFree/Texture2D, D3D11, D3D10 backends; up to two held
  copies). D3D11/D3D10 recordings hold the ring slot (`DX11Capture::Handoff::kHeld`), screenshots a render-target texture
  (`dx11_held_clean_capture`); D3D12 screenshots `dx12_held_screenshot.cpp`. `FlowThirdPartyCapture.AScreenshot*`: CE's
  overlay missing from 2/2 screenshots without the hold.
- d25a969b: new `FlowThirdPartyCaptureFG.*` found DLSS FG, FSR-with-callback and XeFG recording the OSD in 80/80 outputs:
  the trigger was off for every runtime-owned route, and those routes capture at CE's Present site below the chain. Fixes:
  `kHoldForPresentSite` + adoption with PostSL metadata; two presenting threads (XeFG presents real frames on the game
  thread, generated on its presenter); per-thread submission count; trigger in FSR's transparent ECL path; protected-FFX
  quiesce instead of the overlay route latch. Stand-in OSD now submits on the chain's own queue (fakes tag it) - an OSD on
  the game queue hit debug error 907 under FG.
- 21171c7c: no-callback FSR stamped each output at its copy inside AMD's composition batch, before AMD's pacing wait, so a
  generated output took the previous real output's time (flow deltas 0/6944 us, also with the exclusion off). Published
  now at the Present that shows it (`DX12_PublishCaptureAtPresent`, no-callback Present branch); all FG routes are tested
  for 0.5-1.5x output spacing.
- Open: Vulkan (slots are imported external-memory images normalized to UNORM: render-pass/pipeline compatibility and
  imported usage are unproven, no Vulkan flow harness), D3D9/D3D8/OpenGL (capture sinks are not render targets: a GPU
  mirror needs a snapshot surface, i.e. one extra copy per recorded frame), DirectDraw (CPU route). No hardware run of any
  of the above yet; D3D11 has no end-to-end automated test (flow host is D3D12-only).

### 2026-12-02 - Debug-tool paths come from the AppData discovery manifest, not the wiki

- `llm-wiki/debug-tools.md` carried machine paths that had drifted away from the install: Windows SDK
  debuggers under `Program Files` while the SDK resolves them under `Program Files (x86)`; MSVC
  `14.44.35207` while `14.51.36231` (Oct-9 manifest) and `14.52.37025` (Dec-1 manifest) came and went;
  Sysinternals under `%LOCALAPPDATA%\Microsoft\WinGet\Packages`, which does not exist on this machine;
  and `build/msys64/clang64/bin/ffmpeg.exe`/`ffprobe.exe`, which the pinned MSYS2 tree no longer ships
  (it has `clang++.exe`, `llvm-objdump.exe`, `llvm-strings.exe`, `llvm-readobj.exe`).
- The page now resolves every tool from `%LOCALAPPDATA%\LLMDebugTools\debug-tool-manifest.json`
  (`debug-tool-availability.md` and `debug-tool-warnings.txt` beside it, overrides from the uncommitted
  `tool-paths.env`, written by `tools/discover-debug-tools.ps1`), documents the regeneration and lookup
  commands, and requires checking `generated_at`/`project_root`/`tool_paths_env` before trusting an
  entry - the file in AppData had been generated for the `llm-prompt-templates` checkout. The tool
  table keeps purposes only; `regression-testing-and-logging.md` and `refactor-contracts.md` no longer
  pass the removed msys64 `ffprobe.exe` and point at the manifest.
- Regenerated in the user's shell (`pwsh -NoProfile -File .\tools\discover-debug-tools.ps1
  -ToolPathsEnv .\tool-paths.env`, 2026-12-02 11:51): `project_root` is this checkout,
  `tool_paths_env` its (absent, tolerated) `tool-paths.env`, zero warnings, and all 28 modeled tools
  resolve - SDK debuggers x64/x86/arm64, MSVC `14.52.37025`, Sysinternals and ffmpeg/ffprobe 8.1.2
  from `%LOCALAPPDATA%\SecurityAuditTools\bin`. `debug-tool-warnings.txt` is absent because the
  helper pipes an empty collection into `Set-Content` then, so the page now says the file only
  appears when an override fails.
- Deleted the two stale generated copies this exposed: `build/debug-tools/` and
  `build/verification/audio-audit-tools/` held 2026-10-09 manifests naming MSVC `14.51.36231` (gone) and
  were read by nothing - only `llm-wiki/debug-tools.md` mentioned them. Generated manifests stay in
  `%LOCALAPPDATA%\LLMDebugTools`; `multi-audio-capture.md` also stops pointing at that directory for
  the audit ffmpeg, which never lived there (the manifest named the security-audit build).
- Verified: the documented lookup snippet resolves `cdb.exe` and its architecture rows from the real
  AppData manifest, `tools/tests/test_debug_tool_discovery.ps1` passes, and every repository-relative
  path the page keeps exists. The helper stops on `WinDbgX.exe` under a write-sandboxed agent (the App
  Execution Alias is access-denied to `Test-Path` there but resolves normally in an ordinary shell), so
  the page says to read the manifest fields directly then and report the reduced coverage.

### 2026-12-02 - D3D12 clean capture now carries CE's own overlay (capture_include_overlay)

- Retest of e8d4720b on 0.1.7574 (session `20261202_092925`, Strange Brigade DX12 + RTSS + Steam,
  `capture_include_third_party_overlays=false`): recording smooth (Publish frame 1 -> 1345 in 10.5 s, 1262 CFR frames,
  RTSS excluded) but CE's own overlay was missing too. The hook said why: `capture_include_overlay is not applied to
  this recording ... recorded from the clean pre-third-party copy without CE's overlay` - a documented precedence
  (the clean copy precedes CE's overlay pass because CE presents below the foreign chain), not a regression.
- Fix: the clean copy is held instead of published (`SharedCaptureD3D12::Handoff::kHeld`: copy executed, fence value
  reserved in `m_FenceValues`, no Signal, no current frame); the same Present's normal overlay pass repeats its draws
  onto it via `RendererBackend::SetMirrorRenderTarget` (DescFree x64 and Texture2D x86 backends; same list, upload
  slot and pipelines), then `SubmitOverlayDraw` -> `DX12_ReleaseHeldCapture` signals on the copy's queue and writes
  the ring. ProcessFrame exit releases a copy no pass drew onto (reason logged); `CaptureFrame` refuses while held.
  Cost: two barriers, one RTV bind and the overlay's draw calls again per recorded frame; no extra full-frame copy.
- Rejected: drawing CE's overlay onto the back buffer at the pre-point (puts RTSS/Steam above CE, against the
  0.1.5960 draw-order requirement), a second full RenderOverlay into the capture list (second layout pass plus an
  upload slot guarded by another fence), a private full-frame copy (extra 4K copy per frame).
- Verified: `FlowThirdPartyCapture.CEsOwnOverlayStaysInEveryFrameRecordedWithout{TheOsd,AD3D11On12Osd}` record 0/24
  frames with CE's overlay with the hold disabled, 24/24 with it, OSD in none (640x400 frame: CE's overlay spans about
  180x130 px and covered the whole 256x160 default).
- VALIDATED on hardware (0.1.7575, session `20261202_104440`, user: "seems to work now"): recording 2
  (`captureThirdPartyOverlays=0`, `captureOverlay=1`) logged `CE's overlay drawn onto the clean pre-third-party copy`
  once, no `recorded without CE's overlay`, `Held clean capture dropped` or `capture refused` lines; Publish advanced
  ~140 frames/s (1047 -> 2289 in 9 s), 1107 CFR frames, finalization healthy. Recording 1 ran with the exclusion off.
- Open: screenshots (`screenshot_include_overlay`) and D3D11/D3D9/Vulkan still let the exclusion win over CE's
  overlay; the shared rule is `ShouldHoldCleanFrameForOwnOverlay` (common/overlay/third_party_capture_policy.h).

### 2026-12-02 - D3D12 capture exclusion froze recordings: DXGI's present list taken for Steam's

- Strange Brigade DX12 + RTSS (D3D11On12 OSD) + Steam, `capture_include_third_party_overlays=false`, 0.1.7572
  (session `20261202_084223`): no crash, but the hook published 2 frames in the 20 s before a focus loss (`Publish
  frame=1` 08:42:52, `frame=2` 08:43:07) and ~10 in the whole recording; the encoder waited 15 s for its CFR start
  frame and the video repeated one frame. `Pacing capture skip` logged once per frame (~140/s); no contention counters.
- Cause (regression from 563a4228, never released): `tracks command list 0CB562F0 created by gameoverlayrenderer64.dll
  through a system translation layer` at 08:42:36.380, 4 ms after `CreateSwapChain: CALLED` - DXGI's own present list,
  created inside Steam's CreateSwapChain hook. DXGI submits it inside every Present, after ProcessFrame reset the frame
  state; the pre-route fired there (gameFrameSubmitted is true because that submission itself is counted), cadence-
  skipped 0.1 ms after the Present site's gate charge, and marked the *next* frame captured, so neither site copied it.
  The rare success (frame 1) came when that submission ran >1.8 ms after the charge.
- Fix: only a system translation layer (`d3d11on12.dll`, `d3d9on12.dll`) attributes a dispatched creation
  (`IsTranslationLayerModulePath`, `SelectTranslatedRequesterFrame`, `ClassifyDispatchedCreation`); DXGI/D3D12 runtime
  lists stay the system's and are logged as `leaves command list ... to the system`. Harness: the game's swap chain
  can now be created through a stand-in (`GameOptions::createSwapchainThrough`); the RTSS stand-in also patches the
  Present entry and draws an OSD natively or through D3D11On12 (`CEFakeOverlay_InstallOsdPresent`).
  `FlowThirdPartyCapture.*` reproduced it before the fix (1 of 24 frames, `tracked()==1`) and passes after it.
- Rejected: refusing submissions "inside CE's Present" via `IsRecursivePresent`'s scope - it is released before
  `ExecutePresentCore`, so it never covers DXGI's present-time submission (probe: frames still 1/24).
- Open: hardware retest; the pre-route still charges the Present site's cadence gate before its copy succeeds
  (DX11 charges only on success) - a failed pre-overlay copy drops that frame instead of falling back.
