# llm-wiki Log

### 2027-01-01 - Release review slice C: graphics hook isolation and lifetime fixes

- Streamline/FFX installation entry points now enforce `no_sl_ngx_hooks` themselves, covering delayed loads and periodic
  retries. The isolation parser treats quotes as enclosing syntax only at a selector's start and rejects malformed scoped
  lines instead of applying them globally.
- `keep_color_calibration` latches the process-local resolved value at startup, so host target changes cannot alter another
  game's protection. Gamma routes track installation independently and retry transient patch refusals. Its D3DKMT routes
  honor `no_opengl_hooks`/`minimal_dx12`.
- D3D9 passes the real Present HRESULT into pacing; failed submissions do not consume a cadence slot, while recursion
  cleanup still runs. Swapchain witness eviction now selects destroyed records only, preserving destruction notification
  and address-reuse correctness for every live chain.
- Regression coverage was added for each finding. Per the review task's rule, no build or test run was performed here;
  the final merged gate remains pending.

### 2027-01-01 - Driver crash ended a 2.5 h recording; the game stayed unrecordable (tester, RTX 5090, 0.1.7896)

- Session `itsab2`: AV1 NVENC, 4K 225 fps, `split_encode_mode=3` (3 strips), HotS inject, Blender in the background.
  After 9248 s the media process died: `0xC0000005` read of `0x8` at `nvwgf2umx.dll+0x3dc7f0` (32.0.16.2147) on the
  driver's own worker thread (stack: driver frames up to `BaseThreadInitThunk`, no CE frame). The encoder thread was in
  `EncoderDeviceBridge::SignalWorkDone` -> D3D11 Flush, waiting for that worker. Judged a driver bug: no CE warning
  before it, process GPU memory flat (3.1 GB of a 31 GB budget), card at 24 of 32 GB. What put the null there is
  unknown, and so is whether Blender or split encoding took part. Not worked around.
- CE bug behind it: the 16 slots the dead process held (`read=1644141 write=1644157`) were never returned, so
  `SharedCaptureD3D12::Reset` deferred for 18 min (`waitedMs=1124594`) and the recording started at 07:58:37 got no
  frame. Fixed: `FrameSlot::consumerPid` (ABI 97), see `cfr-capture-sync.md`.
- The repair of the interrupted file (about 145 GB on a share, estimated from the packet statistics) was still running
  23 min later without a log line: the controller sets no mediaengine log sink. `MediaEngine_RecoverRecording` now
  takes one, and long repairs log their progress.
- Log only: `Source Sync` printed 384307168201969 s after WASAPI restarted the loopback device position (unsigned
  underflow); it now measures from the new start. No automated test, the value is used nowhere else.
- The engine now starts the recording again after such a crash, at most 3 times in a row
  (`library/04-runtime-modules.md`); before, the recording stayed off until the user noticed, 18 min in this session.
- Pending: a hardware run (end the media process during a recording: a second recording must start and hold frames).

### 2027-01-01 - PostSL keep-alive submitted to the old queue when DXGI reused a swapchain address

- `FlowDLSSUnloadOrder.AChainDestroyedWithoutTheDestroyHook...` failed about 1 in 98 runs with debug-layer id=907. The
  chain PostSL proved last (`lastSuccessfulSwapchain`) is a raw address; the game's new chain got the dead one's
  address, passed as the proved chain, and the explicit-OFF keep-alive drew on its back buffer through the old queue.
- Fix: `swapchain_lifetime_witness::SetDestructionObserver` reports a chain's destruction before DXGI frees it;
  `ForgetDestroyedPostSLSwapchain` then replaces the address with one no chain can have (not null: "PostSL proved a
  chain before" still gates the keep-alive). Log: `DX12: PostSL forgot its proved swapchain`.
- The scenario now asserts on every run that the address is forgotten; it fails without the observer. With the fix 68
  of 68 repeats passed, one of them with real address reuse.
- Not covered: a chain whose witness DXGI refused, and the other remembered addresses
  (`LastSuccessfulNormalOverlaySwapchain`, `LastProvenOriginalQueueSwapchain`, `LastSwapchainQueueCaptureSwapchain`).

### 2027-01-01 - BioShock -dx9: D3D9 cap escaped under V-Sync; MHC2 correction lost while it runs (open)

- Limiter: fixed, see the D3D9/D3D8 entry in `frame-pacing-and-limiter.md`. Hardware run pending.
- MHC2 display calibration is off while the game runs (user report). No CE code calls a gamma or colour-profile API
  (only the D3D8/D3D9 wrappers forward `SetGammaRamp`), so it is unrelated to the limiter. The game imports GDI
  `SetDeviceGammaRamp`. It asks D3D9 for exclusive fullscreen (`Windowed=0`), but the Windows volume slider shows over
  it without a display change, so Windows presents it through a flip chain (fullscreen optimizations) and exclusive
  mode itself is an unlikely cause. The ramp call is the suspect, unproven; Microsoft documents its interaction with
  calibration as undefined.
- New option `[Graphics] keep_color_calibration` drops and logs the game's ramp writes (`post-processing-sharpen.md`).
  If BioShock's log shows none blocked and the calibration still goes, the ramp theory is wrong.

### 2027-01-01 - Confined (sandboxed) gate runs still produce an installer

- Sandboxed gate runs aborted at the test phase before packaging whenever a test failed (the registry-persistence
  test cannot write HKCU under the harness sandbox), so no installer reached `build/packages`. `build.py` now detects
  confinement (`RR_SANDBOXED`, or `CE_CONFINED=1` for other sandboxes) and defers a failed test phase: the build
  continues through the remaining stages and packaging, the installer is still produced, and the gate still exits
  nonzero with a warning. Unconfined runs are unchanged (fail fast, no installer on test failure). Verified by an
  unfiltered sandboxed gate (0.1.7904): installer produced despite the environmental registry-test failure, exit 1;
  FG flow 347/347 passed, re-confirming the filtered run's single flow flake was not a regression.
- PR #34 review round 1 refined the claim set (findings 1-4): deferral now happens only when the run would actually
  package a setup installer (full product run on Windows via `should_package_outputs` + `IS_WINDOWS`); runs that
  produce no setup artifact (`--skip-package`, `--sanitize`, isolated, tests-only, `--no-build`, non-Windows) keep
  the immediate exit-1 abort. A confined sanitizer regression child aborts with dedicated exit code 75
  (`DEFERRED_TEST_FAILURE_EXIT_CODE`) so the parent maps it to deferral in both parent paths (sequential and
  concurrent) instead of aborting before packaging; any other child failure still aborts. The end-of-main installer
  claim is now conditional on `build/packages/captureengine-setup-<version>.exe` actually existing (otherwise it logs
  that no installer was produced); the gate exits 1 in all deferred cases. Regression coverage added in
  `tools/tests/test_packaging.py` (confined deferral matrix, child exit-code mapping, parent status mapping,
  artifact-honest final message, wiring pins) and `tools/tests/test_flow_failure_logs.py` (phase-failure ->
  deferral chaining). AGENTS.md bullet updated to match.
- Notes: a `--gtest-filter` run also skips the Python tool self-tests (`run_tests` returns early when a filter is
  set) - one more reason the unconfined full gate stays the authoritative check. Rotation: the PR #32 review-round
  entries and older same-day entries moved to `llm-wiki/log/archive-2026-W53c.md`; README table refreshed.

### 2026-12-31 - Review round 4 on the DXGI output unwrap: return-site-safe x86 patch layout + termination-claim corrections

- Finding 1 (High): the round-3 x86 layout displaced 8 bytes at +10 (the 5-byte call PLUS the instruction at +15),
  and CDB confirms the helper at dxgi+0x559A4 returns to +15 - a thread suspended inside the helper passes
  `ThreadQuiescence::IsRangeSafe` (IP outside the patch range) and then returns into CE patch bytes. Fix: for
  `kPushImm32MovEax` only, the inline patch is now JUST the five-byte call replaced by a bare `jmp rel32` to an
  out-of-line stack-undo stub (`BuildStub`: `83 C4 04` add esp,4 + `jmp rel32` detour, on its own finalized RX/CFG
  page). `PatchSize`=5 so the displaced range is exactly the call; the trampoline jumps back to +15 (continueAddress
  = resume+displaceSize), so the helper's return site is never overwritten - a suspended thread returns to intact
  original code. Stack semantics hand-traced for both paths: every flow reaching +10 has executed [0,10) (original
  flow, foreign trampolines, bypass trampolines), so on stub entry esp points at the pushed imm32 slot with the
  caller's return address at +4; `add esp,4` restores the entry state and the detour is entered as if called
  directly; the trampoline re-runs [0,10) + the relocated call, the helper returns into the trampoline's jump-back,
  which lands on +15 with the same stack shape (re-pushed imm32 slot) as the original flow. Gate
  `IsDisplacedRangeStubSafe` refuses any displaced range that is not exactly the five-byte E8 call (indirect calls
  would put their return site inside a wider patch). Frame-pointer kinds are byte-for-byte unchanged (inline undo +
  jump, no stub, no gate). Stub page freed on install rollback (patch never written, nothing references it) and
  retained on removal like the trampoline (foreign saved chains may hold the patched entry bytes).
- Finding 2 (Documentation): the round-3 wiki claim that `IsProcessTerminating()` is "true only on DllMain
  DLL_PROCESS_DETACH, lpReserved!=NULL" was wrong - main_dllmain.cpp also sets it in the std::atexit handler (~52)
  and the dynamic-detach path (~386). Corrected in this log, in the `hook_common.h` declaration comment, and in the
  detour comment in dxgi_shared_fullscreen_state.cpp; the predicate itself is unchanged (reviewer-confirmed sound).
  The round-3 commit message carries the same wrong claim and stays as history.
- Verification: NO build/test run per this loop's user policy; hand-traced byte-level patch layout for both prologue
  kinds, stack arithmetic on both stub paths, the suspended-thread scenario, and the quiescence range shrink
  ([10,15) instead of [10,18)). Tests: `tests/test_deep_hook_x86_policy.cpp` updated for the new layout (PatchSize
  5, entry patch = bare jmp to stub with rel math, BuildStub byte trace, `IsDisplacedRangeStubSafe` gate cases,
  return-site invariant `resume+displaceSize == +15` with the suspended-thread trace documented); frame-pointer
  tests unchanged byte-for-byte. existing round-2/3 unwrap tests unaffected (detour function unchanged).
- Rotation: the 2026-12-28..12-30 entries moved to `llm-wiki/log/archive-2026-W53b.md`; README table refreshed.
- Commits: `c31620257` (stub layout + installer + policy tests), `bdd9bcdeb` (setter-comment corrections), plus this
  log entry and the rotation.

### 2026-12-31 - Review round 3 on the DXGI output unwrap: x86 prologue support + dormant-window predicate fix

- Finding 1 (High): the x86 deep hook deterministically refused this machine's dxgi!SetFullscreenState prologue
  (CDB: slot 10 at dxgi+0x2FD30 opens `68 C0 02 00 00` push 0x2C0 / `B8 imm32` / `E8 rel32` - no frame pointer), so
  with Steam loaded no native hook installed and raw chains stayed exposed on x86. Fix in
  `hook/hooking/deep_hook_x86_policy.h`: `PrologUndo` gains a `Kind` enum; `TryAnalyzeProlog` accepts EXACTLY the
  ten-byte analyzed shape `68 imm32 B8 imm32` and nothing else new - any E8/E9 inside the analyzed range keeps the
  strict refusal (an in-range control transfer would execute twice: once on the way to the patch, once in the
  trampoline re-run). Stack restoration: push imm32 does esp-=4, mov eax none (EAX volatile), so `BuildPatch` emits
  `83 C4 04` (add esp,4) + `jmp rel32`, returning esp to the caller's return address exactly. Relocated execution:
  the resume-offset walk lands at +10, so the `call rel32` sits in the DISPLACED range where the existing
  `GetRipRelativeDispOffset` + `Rel32` fixup relocates it (E8/E9 are PC-relative on x86 too) - verified by reading
  and pinned by a Rel32 round-trip test; the verbatim copy [0,10) holds no PC-relative bytes (strict gate). x64
  untouched (separate `TryAnalyzeDeepHookProlog`). Deliberate narrow gate, flagged for the reviewer: if the resume
  offset ever lands past the call (exotic fill-byte patches), the validator refuses and the site policy applies -
  an in-range call was rejected as a double-execution hazard reading cannot clear.
- Finding 2 (High): the detour forwarded wrapped targets unchanged under `IsShuttingDown()`, but
  `RequestHookShutdown()` also runs on ordinary host disconnection (main_host_lifecycle.cpp:199) while the game
  keeps running - the dormant window reintroduced the crash. Fix: the passthrough now keys on
  `IsProcessTerminating()` (main.cpp: set by three paths - DllMain DLL_PROCESS_DETACH with lpReserved!=NULL, the
  std::atexit handler in main_dllmain.cpp, and the dynamic-detach path; the round-3 "true only on DllMain detach"
  claim was wrong, corrected in round 4). Audit: all
  round-1/2 output sites DeWrap at every forward including shutdown paths; resize detours forward no outputs.
  Adjacent pre-existing, out of scope: `DetourD3D11CreateDeviceAndSwapChain` forwards pAdapter unchanged in both
  paths (adapter-class).
- Verification: NO build/test run per this loop's user policy; hand-traced prolog bytes, stack arithmetic, rel32
  round-trip, resume-offset walk, refcounts. Tests: `tests/test_deep_hook_x86_policy.cpp` gained observed-bytes
  acceptance/refusal cases, the add-esp-4 patch trace with rel math, and the Rel32 round-trip;
  `tests/test_dxgi_output_unwrap.cpp` gained the host-disconnect regression (RequestHookShutdown..ResumeHookRuntime
  must still unwrap; the test host stubs IsProcessTerminating()=false) and predicate pins - all hand-traced to fail
  without the fixes and pass with them. Commits: `6d5ee1f44` (x86 prologue support + policy tests), `cc277a7f6`
  (detour predicate + unwrap tests), plus this changelog/wiki entry. recent.md sits at 233 lines (~230 threshold) -
  rotate on the next pass.

### 2026-12-31 - Review round 2 on the DXGI output unwrap: native SetFullscreenState body boundary + Streamline revert

- Finding 1 (High): raw chains still exposed the crash. `AssignCreatedSwapchain` (dxgi_factory_wrap.cpp) returns raw
  chains on several paths and `Wrapped_D3D10CreateDeviceAndSwapChain` returns raw chains in D3D10 compatibility mode,
  while EnumOutputs still hands out `CWrapDXGIOutput` wrappers - so a game holding a raw chain plus a wrapped output
  called SetFullscreenState straight into real DXGI with no CE hop to sanitize pTarget. Fix: a native body detour,
  `DXGIShared::DetourSetFullscreenStateUnwrapOnly` + `InstallFullscreenStateUnwrapHook` in the new
  `hook/present/dxgi_shared_fullscreen_state.cpp`, modeled exactly on `InstallResizeReconciliationHooks`: vtable slot 10
  (Present=8/GetBuffer=9/ResizeBuffers=13 per `vtable_slot_owner.h`), `IsAddressInsideSystemDXGI` ownership guard
  (refuses foreign-owned slots and CE wrapper vtables), deep hook BELOW the foreign entry via
  `InstallDeepHookPublishedWithRetry` with `kAssumedForeignEntryPatchSize` (foreign chain order preserved - a later
  slot-hooking overlay patches the untouched entry and its trampoline still reaches CE), entry-prepend fallback only
  when no overlay is loaded, one process-wide claim latched on the vtable (all CDXGISwapChain instances share it), x86
  covered by the same deep-hook machinery (`deep_hook_x86_policy.h` hot-patch prolog analysis; refused prologs fall
  back to the site policy). The detour forwards the chain pointer untouched and unwraps only pTarget; during
  loader-lock teardown it forwards unchanged rather than QI a possibly foreign output. Witnessed from 13 real-chain
  sites (factory wrapper `AssignCreatedSwapchain`, 3 device-and-swapchain export hooks, 3 dx11 detours, dx12 temp
  bootstrap, 3 dx12 create detours, deep hook, late-attach `RefreshPresentHooksForRealSwapchain`) - all in TUs that are
  NOT linked into unit_tests.exe, because `NoteSwapChainCreated` is directly called by
  `test_dxgi_color_space_knowledge.cpp` and pulling the InlineHook-referencing installer into that retained graph
  would break the test link (present/ files reference InlineHook symbols today only because --gc-sections strips the
  unreferenced installers).
- Finding 2 (Medium): the round-1 Streamline bridge `DeWrap(target)` was overstated - target goes BY VALUE to the
  sl.dlss_g plugin callbacks, so the unwrap cannot change the interposer's subsequent native call, and the post-hook
  runs too late. Reverted both hooks to the original forwarding (file now byte-identical to origin/main); the native
  body boundary from finding 1 is what covers that path (the interposer's native SetFullscreenState call passes
  through the detoured DXGI body).
- Verification: NO build/test run per this loop's user policy; hand-verified by reading (detour chaining through the
  published trampoline, refcount traces unchanged from round 1, test-link safety via the TU analysis above).
  `tests/test_dxgi_output_unwrap.cpp` gained a REAL behavior test of the raw-chain scenario through the actual detour
  (present/ is linked into unit_tests; the trampoline global is set to a fake original: chain identity preserved,
  target unwrapped, refcounts net-zero, foreign/null passthrough, fail-closed without predecessor), a policy behavior
  test, and source-text wiring assertions for the installer and all 13 witness sites; the obsolete Streamline wiring
  test was removed. Hand-traced to fail without the detour and pass with it.
- Rotation: the four 2026-12-27 entries moved to `llm-wiki/log/archive-2026-W53a.md` (recent.md past the ~230-line
  threshold); README table refreshed.
- Commits: `137b00a04` (Streamline revert), `829608cb4` (native boundary + witnesses + changelog), `3212208c2` (tests),
  plus this log entry and the rotation.

### 2026-12-31 - DXGI output unwrap contract: a wrapped IDXGIOutput never reaches real DXGI (BioShock/Steam Alt+Enter crash)

- Root cause (reviewer dump analysis, AV 0xC0000005 in capture_hook_x86.dll at 0x4464B9): BioShock 2007 x86 DX10 crashed
  on Alt+Enter with the Steam overlay loaded. `CWrapDXGISwapChain::SetFullscreenState` forwarded the game's IDXGIOutput -
  a `CWrapDXGIOutput` from `CWrapDXGIAdapter::EnumOutputs` - unchanged into the real swapchain; real DXGI called vtable
  slot +0x84 (beyond the wrapper's implemented interface set) and executed the IDXGIOutput6 type-name string as code.
- Fix: new `IID_CWrapDXGIOutput` marker + `ICWrapDXGIOutput::GetReal()` in `hook/wrappers/wrapper_base.h`, mirroring the
  `IID_CWrapDXGIAdapter` pattern (marker QI AddRefs, DeWrap Releases - net zero; returned real pointer borrowed).
  `CWrapDXGIOutput` inherits the accessor and answers the marker in QueryInterface BEFORE the fallthrough to m_pReal;
  `GetReal()` returns the base `m_pReal`. DeWrap's matrix gained the output row; foreign/raw outputs fail the marker QI
  (E_NOINTERFACE, no AddRef) and pass through unchanged; null stays null. The FG/Streamline block-GUID list is untouched.
- Applied at every audited wrapped-output -> real-DXGI hop: swapchain `SetFullscreenState`; all 9 `pRestrictToOutput`
  forwards in `dxgi_factory_wrap.cpp`; dx11 `DetourCreateSwapChainForHwnd`; dx12 entry/global/deep
  `CreateSwapChainForHwnd` detours (top-of-function unwrap covers all downstream forwards incl. E_ACCESSDENIED retries);
  `vulkan_dxgi_fifo_present.cpp` factory body detours. (The Streamline bridge hooks listed here initially were reverted
  in review round 2 - see the newer entry above: target goes by value to the plugin callbacks, so unwrapping there
  cannot change the interposer's native call.)
- Audited and left: `GetFullscreenState`/`GetContainingOutput`/`GetRestrictToOutput` return REAL outputs to the game
  (real->game direction, safe to pass back); `scanout_stall_report` only QIs/releases its output; CE-internal creates
  pass null outputs; `CWrapDXGIOutput` methods forwarding `pConcernedDevice`/`pDevice` are the device bug class
  (pre-existing, separate pass). Residual: a game holding a real chain (FG bypass) plus a wrapped output calling
  SetFullscreenState directly on the real chain had no CE hop to sanitize (no such detour existed at this point);
  review round 2 closed it with the native body boundary - see the newer entry above.
- Verification: NO build/test run per this loop's user policy; correctness by code reading and hand-traced refcounting.
  `tests/test_dxgi_output_unwrap.cpp` adds DeWrap behavior tests (identity, net-zero refs, idempotence, marker QI
  balance, foreign refusal) plus source-text wiring assertions per site; hand-traced to fail before the fix and pass
  with it. The orchestrator runs the one build after review greenlight.
- Commits: `22e15427d` (marker + contract), `54cfb6ec8` (sites + changelog), `6d0f7b1ea` (tests), plus this entry.

### 2026-12-31 - A source per sensor in the settings

- The sensor selectors take `nvml`, `nvapi`, `windows` and `lhm` beside `auto`, `off` and an identifier; no new keys, no protocol or ABI change.
  Rules: `overlay-host-telemetry.md`, "A source per sensor". Rejected: falling back to `auto` when the chosen source cannot deliver, since the
  value would then come from somewhere the setting does not say.
- Checked with fake drivers and the browser step only; not yet with real drivers, nor on a PC with an integrated GPU beside the NVIDIA card.
