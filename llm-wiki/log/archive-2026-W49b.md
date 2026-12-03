# llm-wiki Log — Archive 2026-W49b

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
