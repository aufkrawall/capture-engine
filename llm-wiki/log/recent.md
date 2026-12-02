# llm-wiki Log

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

### 2026-11-24 - FFmpeg 9.1 stable pin and release-gate robustness

- Upstream released FFmpeg 9.1 as annotated tag `n9.1` (`9d106a4c...`), peeling to commit
  `74e4393595cf2b5857f0da925c4e0dd74ea306e5` with tree `eed36c7cb77a542a4dcbda4805fafeec0ade05e7`.
  Both `git.ffmpeg.org` and `github.com/FFmpeg/FFmpeg` report the same tag object and peeled commit.
  The release source contains `AAC_CODER_NMR` and the `aac_nmr_speed` encoder option.
- Replaced the pre-release `fb306509...` pin with `n9.1`. All seven CE FFmpeg patches apply in order, the
  clean source build records commit `74e43935`, the bundled `avcodec-ce-63.dll` reports ProductVersion
  `n9.1` (file version `63.24.100`), and the full native/Python suite passes. Focused evidence:
  `AudioEncoderContractTest`, `AacNmrRuntimeTest`, and `AacNmrBudgetTest` (15/15).
- Release run `45309314055` failed at the final ratchet because three GPU-load test argument comments
  named the wrong parameters; its fatal lint exit also raced concurrent packaging and produced an
  interpreter-shutdown error. Commit `8be40e7b` fixed the labels, refreshed the full clang-tidy scope,
  and drains packaging before re-raising the lint exit. Run `45316494885` was cancelled when the
  FFmpeg-stable requirement landed; neither failed/cancelled run created a tag or GitHub release.
- Release run `45321475462` passed the source build, sanitizer, unit, flow, Python and lint gates but
  failed corresponding-source packaging because it compared checkout HEAD (`74e43935...`) to the tag
  string `n9.1`. `build_corresponding_source.py` now peels commit/tag refs to the expected commit before
  checking HEAD; the compatible manifest records both `n9.1` and `74e43935...`. Real staging of all
  11,105 files and all seven patches passed.
- Release run `45326642405` succeeded in 43m31s on commit `f507bf31` and published non-draft,
  non-prerelease `v0.1.7162` with all six assets. `gh attestation verify` passed every asset against
  `release-stable.yml`, `refs/heads/main`, and source commit `f507bf31`; the downloaded product's
  `avcodec-ce-63.dll` reports ProductVersion `n9.1`, and the corresponding-source manifest records
  `n9.1` plus commit `74e43935...`.
- The first post-release promotion exposed that `manage_changelog.py` flattened nested release bullets
  through its validation parser. Extraction now returns each section body verbatim (minus only the
  `Changes since` baseline line), with regression coverage for nested detail; the live changelog and
  GitHub release notes were regenerated from the preserved structure.

### 2026-11-22 - AMD AMF option compatibility fixes, codec-open trace capture, template curation

- Audited `mediaengine/video/video_encoder_backend_options.cpp` against bundled FFmpeg `amfenc_{h264,hevc,av1}.c` and
  AMF 1.5.2 docs/samples (`AMF_Video_Encode*_API.md`, `AMF_Video_PreAnalysis_API.md`, `DisplayDvrPipeline.cpp`):
  - **Planner fixes (`bb3cec2a`):** made `[AMF] preanalysis` tri-state (`auto|disabled|enabled`, default `auto`) so
    `CQ`/`QVBR`/`HQVBR`/`HQCBR` enable PreAnalysis automatically instead of forcing `preanalysis=0`; prevented
    simultaneous encoder-side (`vbaq`/`aq_mode`, `high_motion_quality_boost_enable`) and PA AQ/boost flags; always
    emitted `pa_lookahead_buffer_depth` (raising `0 -> 1` for TAQ/PA boost, using DX11 gaming `pa_taq_mode=2`, and
    raising `async_depth > lookahead`) so AMF's 11-frame default cannot deadlock a smaller `async_depth`; guarded CQP
    (incl. `av1_amf` `aq_mode`), non-CBR `filler_data`, low-latency `preencode`, 10-bit P010 PreAnalysis (fail closed
    on PA-dependent RCs, clean degradation for optional PA assists), and `1..51` QVBR / `1..255` AV1 CQP bounds.
  - **Open-failure trace diagnostics (`9aecb93c`):** `hwcontext_amf.c` logs `AMF_TRACE_WARNING`/`ERROR` through
    `av_log(..., AV_LOG_DEBUG, ...)`, which `CaptureEngineAvLogCallback` previously dropped at `AV_LOG_INFO`. Added
    `ScopedAvOpenDebugCapture` (`mediaengine/engine/av_log_open_capture.{h,cpp}`) to retain a bounded, redacted tail
    during `avcodec_open2` and flush it only on failure (zero noise on success; tail line also in `encoder_auto_probe`).
  - **Template & hardware probe:** commented out advanced/streaming-only `[AMF]` keys in `config.ini.template` while
    keeping full parser compatibility, and added `tests/test_amf_matrix_probe.cpp` (always-run FFmpeg `av_opt_set`
    matrix check + opt-in `DISABLED_PrintHardwareCompatibilityMatrix` for real Radeon hardware). Live AMD hardware
    validation remains pending (no Radeon GPU on dev host).

### 2026-11-21 - ReLimiter 4.0 / ReShade add-on coexistence (5 root causes fixed)

- User report: with Capture Engine injected alongside ReLimiter 4.0 (`relimiter.addon64`), ReLimiter disabled frame
  pacing due to "unknown FG source" and its performance overlay stopped working. Source audit of ReLimiter v4.0.0
  against CE identified five generic hook-coexistence bugs (fixed across 4 commits: `070ae4c8`, `2371b142`,
  `e987ab5`, `922667a0`):
  1. **DACL-protected peer threads** (`070ae4c8`): ReLimiter's permanent hook-installer thread denies
     `THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT` (`0x1A`) to `WinWorldSid`, causing CE's
     Toolhelp thread walk (`WalkCurrentProcessThreadsViaSystemSnapshot`) to abort with `ERROR_ACCESS_DENIED` ->
     `QuiesceFailure::kEnumeration`. Both `NtGetNextThread` and Toolhelp walks now fall back to
     query-only handles (`ThreadAccessVisitor`) and `ThreadQuiescence` skips DACL-protected peers (kept open across
     passes so snapshots stay stable, logged post-resume) while still failing closed on normal `SuspendThread` errors.
     Verified with a real-kernel DACL test on both `NtGetNextThread` and forced Toolhelp paths (`test_thread_quiescence.cpp`).
  2. **ReShade add-on IAT/GetProcAddress & NVAPI flip-metering exclusion** (`2371b142`): `.addon64`/`.addon32`/`.addon`
     modules were missing from `IsThirdPartyOverlayModulePath` (`module_table.h`), so CE patched `relimiter.addon64`'s
     IAT (`GetProcAddress` -> `DetourGetProcAddress`) and `flip_metering_bridge::MaybeAnswerQueryInterface` handed it
     `Observed_SetFlipConfig` instead of `nvapi64.dll`'s real `NvAPI_D3D12_SetFlipConfig` (breaking `FlipMeteringFlowing`).
     ReShade add-ons are now excluded from IAT/GetProcAddress interception (without inflating tracked-overlay counts),
     and third-party overlay/add-on callers receive native `NvAPI_D3D12_SetFlipConfig` unwrapped.
  3. **Streamline feature-function wrapper substitution** (`e987ab5`): `Hooked_slGetFeatureFunction` unconditionally
     replaced `*outPtr` for `slDLSSGSetOptions`/`slDLSSGGetState` even when CE's direct inline hook on `sl.dlss_g.dll`
     succeeded — breaking ReLimiter's `StreamlineQueue_SetFeatureModule` range discovery (`capture_hook_x64.dll` instead
     of `sl.dlss_g.dll`) and letting games bypass ReLimiter's MinHook entry hooks. Wrapper substitution now runs only
     when the inline hook is unavailable, and never for third-party overlay/add-on callers.
  4. **Native D3D12 command queue vtable patching** (`922667a0`): CE patched `ID3D12CommandQueue` vtable slots `[10]`
     (`ExecuteCommandLists`) and `[14]` (`Signal`) in place, breaking ReLimiter's `RuntimeMethods`/`MatchesQueue`/
     `IsD3D12Method` checks that require those slots to stay inside `D3D12Core.dll`/`d3d12.dll`. Native D3D12 queue
     methods are now intercepted via `InlineHook::InstallPublished` (leaving vtable slots untouched in `D3D12Core.dll`),
     separating native identity from callable inline trampolines; non-native/proxy queues keep `VTableHook::Create`.
     Verified with unit tests (`Dx12QueueDispatchPolicyTest`) and headless WARP flow test
     `FlowQueueDispatch.NativeD3D12QueueKeepsVTableSlotsInD3D12Core`. Live in-game ReLimiter 4.0 hardware retest pending.
