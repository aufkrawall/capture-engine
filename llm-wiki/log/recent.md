# llm-wiki Log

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

### 2026-11-30 - `0xC0000420` is recorded, not dumped

- Recorded the dump-policy invariant in `regression-testing-and-logging.md`: `0xC0000420` left
  `IsInherentlyFatalExceptionCode`, so `ClassifyFirstChanceException` records it (`kRecordFault`) instead of dumping
  it - an assertion is control flow for its raiser, the same reasoning as the `STATUS_BREAKPOINT` precedent, and
  dumping one latched `g_DumpSuccessfullyWritten`. Reference case HotS under DXVK, session `logs/20261130_140011`
  (build 0.1.7550): 339 records of the same assertion at one address in the game's own image, and under the old
  policy the first cost ~190 ms of `MiniDumpWriteDump` (14:00:41.937 - 14:00:42.126) and spent the process's single
  dump budget, while the other 338 logged only `Dump already successfully written by previous handler, skipping`.
- Not verified here: the source edit that removes the code from `IsInherentlyFatalExceptionCode` and its
  `tests/test_crash_dump_policy.cpp` case belong to another unit, and this documentation unit read neither.

### 2026-11-30 - HotS's repeated assertion is not a Reflex/NVAPI symptom

- Corrected a wrong causal claim in `frame-pacing-and-limiter.md`: session 20261026's late `nvapi64.dll` resolve next
  to repeated `0xC0000420` had read as NVIDIA Reflex/NVAPI initialisation causing HotS's assertion. Session
  `20261130_140011` (build 0.1.7550) refutes it - Reflex was already suppressed for that present path before the game
  raised anything (`ReflexLimiter: Suppressed for DXVK`, `vulkan_layer.log` line 27, 14:00:20.463), its D3D-side
  limiter only deferred resolution when `nvapi64.dll` loaded (`hook_debug.log` 14:00:37.560), and all 339 assertions
  were recorded anyway, all at one address inside the game's own image (`+0x137A983`, `int 2Ch`), with no CE, DXVK or
  D3D frame on the faulting stack. The page now states what is known and that it is unknown whether HotS raises the
  same assertion without DXVK, or without CE injected at all.

### 2026-11-30 - Limiter diagnostics: paced vs skipped cadence slots (HotS/DXVK 140 configured, 142.84 presented)

- Root cause, confirmed and recorded as an invariant in `frame-pacing-and-limiter.md` ("Queue-depth and limiter
  invariants"): HotS under DXVK held `FpsLimiter.general_fps=140` and presented 142.84 fps (median present interval
  7001 us) because the duplicate-present window skipped 17 of every 600 cadence slots (`applyActiveDedupCount_`,
  `apply.h:729`). A skipped callback runs no wait, so the grid advances only on paced callbacks while the skipped
  callback still forwards its Present. The limiter's own numbers could not show it: `instFps` divides by
  `now - lastApplyEntryQpc_` and `avgFps` by `now - localStatsIntervalStart_`, both of which advance only on the paced
  path (`frame_pacing.h:126,130,161,174`) and are zeroed by Apply's transition resets (`apply.h:152-165,387-399`).
  17/600 = 2.83%; zero-cost bound 140 x 600/583 = 144.1 fps, measured 99.1% of it (~12 of the 17 skipped callbacks
  reached the screen, ~5 were coalesced). The presented rate is the presentation meter's:
  `[Overlay] Pacing health: source=presentation` (`overlay_adapter_render_frame.cpp:124`).
- The 120-frame line in `fps_limiter_trace.log` and its short `hook_debug.log` form now report it per window, ahead
  of the wake/stamp blobs (TraceLog formats into `sizeof(buf) - 32` and drops the tail silently), e.g.
  `pacing=paced:120 dedupSkipped:3 impliedMaxFps=144 [DEDUP ESCAPE]`, or `pacing=paced:120 dedupSkipped:0` when
  nothing escaped (`cadence_diagnostics.h`). Integer formatting, once per 120 frames, no per-frame work. Base
  cadence only: at a scaled FG grid one paced callback covers `scale` outputs, so the line prints `scale=<n>`
  instead of a rate, `epoch=first` in a cadence's first window (a restart zeroes the paced count but not the escape
  counter), and a lock-contention escape is reported by the boundary-admission line instead.
- The escape count must be a delta: `applyActiveDedupCount_` is process-cumulative and survives the cap/mode reloads
  that zero `localFrameCount_` (`apply.h:152-165,387-399`, `lifecycle.h:130`), so the first shape of this line -
  cumulative escapes against the cumulative paced count - reported a session's ~2400 escapes against 120 paced frames
  after a cap change and never healed. It now diffs against `statsSnapshotActiveDedup_`, latched per emission like the
  `statsSnapshot*` fields, while the paced side is the emit gate's fixed 120. A window a restart splits would compare
  the new cadence's 120 paced frames against a delta that still holds the previous one's tail, so a cadence's first
  window reports its counts as `epoch=first` and no rate.
- An intended-vs-effective divergence line is not possible in `ce::pacing_health`: the module is a sample ring plus
  a pure classifier with no emitter and no timer (`pacing_health_telemetry.{h,cpp}`), so that line needs a home
  beside the `Pacing health` emitter instead.
