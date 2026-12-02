# llm-wiki Log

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

### 2026-12-01 - Chained ECL forward jumped into a departed overlay's memory (Strange Brigade DX12 crash)

- Strange Brigade DX12 + RTSS inject (D3D11On12 OSD) + Steam, `capture_include_third_party_overlays=false`, 0.1.7569
  (session `20261201_220607`): the game crashed with `0xC0000005` during the second recording, ~5.6 s after
  `DllNotification: third-party overlay module unloaded: RTSSHooks64.dll`.
- Evidence chain: `InlineHook: IsAlreadyHooked: Detected JMP rel32 at 00007FFB9BBB9820 (jumps to 00007FFB5BB30178)` ->
  `Prepended CE ... preserving external entry 00007FFB5BB30178 (owner=unknown recognizedOverlay=0)` -> the published
  original `00007FFB9BEE0000` was a trampoline whose jump cell held `0x7FFB5BB30178` (`db` of the crash dump). At crash
  time `!address 0x7FFB5BB30178` is `MEM_FREE`, and the entry bytes at `0x7FFB9BBB9820` are the pristine D3D12Core
  prolog (the component restored them, wiping CE's prepended `E9`). Fault thread stack:
  `SubmitOverlayDraw -> 0x7FFB9BEE0000`; `OverlayPerf submit` stayed normal, so this is a lifetime bug, not cost.
- Root cause: CE publishes a foreign-code forward as the method's "original" whenever it prepends over another
  component's entry jump. Nothing re-decided that forward, and CE's own overlay submit (`realECL`) used it every frame.
- Fix: `GetChainedForward` / `ChainedForwardStatus` / `NoteChainedForwardModuleUnload` in
  `hook/hooking/inline_hook.{h,cpp}`, policy in `inline_hook_policy.h` (`ClassifyChainedForward`,
  `ChooseChainedForward`), fallback `CreateBypassTrampoline` recorded per method in `dx12_queue_dispatch.cpp`
  (`LiveTrampolineForNative` in `Resolve` and `CallableMethodForNative`). While the component is loaded nothing changes
  (Steam/RTSS keep their chain and the exclusion keeps attributing); once its bytes are gone or it restored the entry,
  CE calls its own continuation. Tests: `InlineHookChainedForward.*`.
- Follow-ups: (1) re-install CE's prepended patch after a peer restores the module's own entry bytes - until then the
  exclusion reports `cannot prove ... submission` and records that frame with the overlay's pixels (fails safe);
  (2) hardware retest with an overlay that unloads mid-session.
### 2026-12-01 - D3D12 capture exclusion was dead under the inline ECL hook (RTSS recorded)

- Strange Brigade DX12, RTSS + Steam, `capture_include_third_party_overlays=false`, 0.1.7563 (session
  20261201_212237): no `Captured before third-party overlay` line; CE was below the foreign Present chain, so the D3D12
  trigger was eligible. Root cause: since 922667a0 the queue's `vtable[10]` keeps D3D12Core's method (CE patches its
  body), but `IsOverlayOwnedEclSubmission` still required the slot to equal `DetourExecuteCommandLists`, so an overlay's
  own submission was never proven. Fixed with `InlineEclEntryOwnedByDetour` (CE record + intact entry bytes); see
  `dx12-injection-bootstrap.md`. The command-list-identity route also missed RTSS's lists (0 tracked, cause unknown;
  RTSS may create via `CreateCommandList1`, unhooked) - new `tracks command list` / `cannot prove ... submission`
  lines will show it on the next run. Other APIs classify the immediate caller without a slot check; unaffected.
  Hardware retest pending.
- Retest on 0.1.7566 (20261201_214437) still recorded the OSD: Steam's lists were now tracked and its ECL
  `overlay-owned`, but RTSS never appeared as a list creator or ECL caller. RTSS renders its D3D12 OSD through
  D3D11On12 (RTSSHooks64.dll carries `D3D11On12CreateDevice` / `D3D11on12CreateDevice, queue ...`; d3d11.dll maps on
  the Present thread just before the first frame), so d3d11on12.dll creates and submits the lists. Fix:
  `DXGIShared::ResolveOverlayBehindGraphicsDispatch` (present_origin.cpp) walks the stack only when the creating
  caller is a system dispatch module and attributes the list to the first module above the dispatch run
  (`SelectDispatchedRequesterFrame`); `ID3D12Device4::CreateCommandList1` (slot 51) is classified too, through
  VTableHook alone (an `ExecuteDispatchRegistry` instantiation adds a per-thread cache and pushed capture_hook_x64.dll
  to 16408/16384 TLS bytes). Flow scenario `FlowQueueDispatch.ListsAnOverlayCreatesThroughD3D11On12AreTheOverlays`
  reproduced 0 attributed lists before the fix.

### 2026-12-01 - Third-party overlay capture exclusion documented across all 8 graphics APIs (ABI 79 opt-out)

- Documented the feature in `CHANGELOG.md` (Unreleased), `README.md` ("In-game overlay"), `configuration.md`
  (`[Overlay]` keys plus the ABI 79 layout bullet), `screenshots.md` (the pre-overlay screenshot copy) and
  `dx12-overlay-third-party-coexistence.md`, which now carries the one canonical contract that the other pages
  summarize and cross-reference instead of repeating.
- One shared implementation, not a per-API fork. `common/overlay/third_party_capture_policy.h` holds the demand and
  ordering state machine (`EvaluateDemand` -> `PlanPreOverlayTrigger` -> `PlanPresentSite`), and
  `hook/overlay/overlay_compat_detail/capture_exclusion_classifier.h` classifies the calling module without loader
  work while excluding CE's own modules, frame-generation runtimes (DLSS FG/Streamline, FSR FG, XeFG, Smooth Motion),
  present interposers and OptiScaler. All eight hooked backends - D3D12; D3D11/D3D10; Vulkan; D3D9; D3D8,
  DirectDraw/Direct3D 6/7 and OpenGL - route their own draw/submit interception point through those two headers.
- Config and ABI: `[Overlay] capture_include_third_party_overlays`/`screenshot_include_third_party_overlays` (parser
  booleans, `true` by default, profile-overridable) reach the hook as `OverlayConfig` fields at ABI 79
  (`SHARED_MEMORY_VERSION = 79`), entered in `OverlayConfigEquals` (`hook/overlay/overlay_adapter_internal.h`) and
  the publication hash (`captureengine/injection/inject_config.cpp`), so a live change republishes.
- Capture ordering: `false` captures at the frame's first third-party overlay draw/submit, before that overlay's GPU
  work is forwarded; later overlays in the frame copy nothing, CE's own overlay work and shutdown never trigger it,
  post-process runs once ahead of the copy, and a frame without a third-party draw still captures at the Present site.
  Because that snapshot precedes CE's own overlay composite, the exclusion also outranks
  `capture_include_overlay`/`screenshot_include_overlay=true` on a frame where a foreign overlay draws first; frames
  without one keep the previous behavior. `true` adds no extra pre-overlay capture work. Nothing patches a
  `dxgi!Present` entry or reorders foreign GPU work, and WGC/DXGI Duplication still copy the composited display.
- Verification for the whole feature - build, native/Python suite, and live runtime checks per graphics API - happens
  once at the closing gate on `main` after this documentation branch and the five backend branches merge. No build,
  test or lint ran in this documentation unit, and read scope here was the policy header, the classifier header, the
  ABI/config declarations, the template comment, `config_load_overlay.cpp` and the two hash/equality sites.

### 2026-12-01 - Replay Buffer feature implemented across 5 parallel worktrees (build blocked on fresh MSYS2 `i686-vulkan-*`)

- Implemented the rolling Replay Buffer (`[ReplayBuffer]`, RAM zero-disk-write ring + disk chunk ring with user-selectable `buffer_dir`, sample-exact multi-track A/V remuxer across MKV/MP4/MOV & AAC/ALAC/FLAC/Opus/PCM, `CTRL+5`/`CTRL+6`, tray controls, `cengine.h` v2.2 `CE_MODE_REPLAY_BUFFER`/`ce_replay_save`/`CE_EVENT_REPLAY_SAVED`, `SHARED_MEMORY_VERSION = 78`, and teal `REPLAY` in-game/desktop indicators); see `replay-buffer.md`.
- Verified cleanly: `tools/check_module_boundaries.py` (6263 edges), `tools/check_cengine_exports.py` (32 functions), `tools/check_winrt_blocking_waits.py`, `tools/manage_changelog.py --validate`, 800-line file ceiling across all touched/created files, and 606/608 Python tool self-tests (the 2 errors are `test_packaging.py` requiring `cmake` from MSYS2).
- Blocked on native C++ build/test gate inside this isolated T3 worktree: fresh `build.py` MSYS2 bootstrap fails because upstream MSYS2 removed `mingw-w64-i686-vulkan-headers` and `mingw-w64-i686-vulkan-loader` from `mingw32`, and pre-existing worktrees (where the junctioned `build/msys64` lives) were left untouched per constraints.
