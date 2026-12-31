# llm-wiki Log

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

### 2026-12-31 - Review round 3 on the destruction-callback context: refcount entry-point guards + executable-matching test anchors

- Finding 1: `CWrapDXGISwapChain::Release()` did loader-lock-unsafe work (WrapperLog file I/O, mirrored
  `m_pReal->Release()`) on the final-release path before reaching the guarded destructor, and
  `SetSwapchainWrapperShutdown` has no caller, so its shutdown guard did not cover teardown. Fix:
  `Release()`/`AddRef()` extend their existing shutdown guard with `IsProcessTerminating()`; `Release()`
  deliberately does not decrement the refcount, mirror the release or delete the wrapper on that path -
  the wrapper's chain references keep the real chain alive through teardown (stored pointer cannot
  dangle) and Windows reclaims everything; returning 0 matches the shutdown path's contract. AddRef
  returns the shutdown path's fake count; with Release also stepping aside no concurrent delete can
  dangle it. `IsWrapperZombie()` also treats termination as zombie so the SetPrivateData family steps
  aside. Scope boundary left for the reviewer: QueryInterface/GetDevice/GetBuffer/SetFullscreenState/
  GetFullscreenState/GetDesc have no existing shutdown-style guard and stay unguarded (reachable during
  teardown only from already-terminated threads or now-guarded refcount ops; GetBuffer/GetDesc are
  per-frame hot) - a separate hardening pass if wanted.
- Finding 2: the source-text teardown assertions matched comment text (comments mention
  `IsProcessTerminating()`), so removing the real guards still passed. Fix: assertions now match the
  executable `if (IsProcessTerminating())` plus a `GuardReturnImmediatelyFollows` helper (its own
  `return;` with only whitespace between), and the shutdown log by its quoted literal. Negative-control
  logic verified by simulating the exact find() calls against guard-removed file variants (each removal
  fails the corresponding assertion); no build/test run was performed for round 3 per user instruction -
  the user builds and tests after merge.
- Commits: `95edd6adc` (refcount entry-point guards + pin test + changelog), `27e731d30` (executable
  test anchors), plus this log entry.

### 2026-12-31 - Review round 2 on the destruction-callback context: teardown hang guards + race-test handshake

- Finding 1 (process teardown hang): Windows can terminate a thread while it holds the `CallbackContext` mutex (or
  mid-dispatch, so the in-flight count never drains); a late DXGI dispatch during teardown - from other modules' detach
  routines under the loader lock - would block on that mutex forever, and `~CWrapDXGISwapChain`'s `Invalidate()` drain
  could wait forever the same way. `SetSwapchainWrapperShutdown` has no caller in the tree, so the shutdown early-return
  did not cover this. Fix: `DestructionCallback` returns on `IsProcessTerminating()` (hook/runtime/hook_common.h) before
  `Dispatch` locks the mutex, and the destructor returns before touching the context on the same condition (no
  Invalidate/hold release/cleanup/logging - loader-lock file I/O can deadlock; reclamation left to Windows). Both guards
  share the condition, so the still-registered context is never dereferenced after wrapper free; the cooperative-shutdown
  path (game alive) still invalidates. Wrapper TUs only build with `BUILDING_CAPTURE_HOOK` (checked compile_commands.json),
  so no `VK_LAYER_CE_OVERLAY` guard is needed. Residual, accepted: a dispatch that passed the entry check just before
  termination began can still hit a killed mutex holder - no userspace guard closes that window.
- Finding 2 (race test did not exercise the drain): `destroyStarted` was published before `Invalidate()` entered its
  wait, and `ASSERT_TRUE` could fatal-return with joinable threads (std::terminate). Fix: new test-only
  `CallbackContext::InvalidatedForTesting()` - observing the flag takes the mutex, which `Invalidate()` holds until it
  blocks in the drain wait, so true proves the drain is actively waiting; the test observes only while the body is
  provably inside `Dispatch` (registration hold keeps the context alive), always releases the body and joins both threads
  before any assertion. Negative controls verified: drain wait removed -> test fails; pre-guard lifetime.cpp -> source-text
  assertions fail.
- Note for this environment: `build.py` only parses `--gtest-filter` (hyphen, tools/build/build_cli.py `parse_flag_value`);
  `--gtest_filter` (underscore) silently runs the FULL suite (~6 min). Two slow runs here were that typo, not a test hang.

### 2026-12-31 - Swapchain destruction callback use-after-free fixed with an independently owned context (PR #32 review)

- Review finding on the x86 `STDMETHODCALLTYPE` fix: on the final-Release path `~CWrapDXGISwapChain` deliberately skips
  `UnregisterDestructionCallback` (`ShouldUnregisterSwapchainDestructionCallbackDuringWrapperDestructor` returns
  `!wrapperReleasing && ...`; unregistering there can trip DXGI debug breakpoints with Streamline/FFX/overlays), so DXGI
  kept the registration with `pData =` the raw wrapper. Foreign overlays (RTSS/Steam) can pin the real chain past the
  wrapper's deletion (session 20260813_211734: 3 foreign refs); the chain's eventual destruction then dispatched
  `DestructionCallback` into freed wrapper memory (reads `m_RealSwapchainRefs`, locks freed `m_ResourceLock`, writes
  members). The shutdown early-return path had the same exposure.
- Fix: new `hook/wrappers/dxgi_destruction_callback_context.h` (`ce::swapchain_destruction::CallbackContext<Target>`) -
  pData is now an independently owned context holding the wrapper pointer, an invalidated flag, an in-flight counter and
  two holds (wrapper + DXGI registration, atomic; self-deletes when the last drops). `Dispatch` no-ops once invalidated
  and drains in-flight bodies via mutex + condition variable (body runs without the context mutex, so a Present holding
  `m_ResourceLock` delays only the body); `~CWrapDXGISwapChain` invalidates at the top (before the shutdown
  early-return) and drops the wrapper hold at the end, also dropping the registration hold when its unregister
  succeeded. Unregister-skip policy unchanged. A context whose chain stays pinned until process exit lives as long as
  the chain (unavoidable without unregistering). Tests: `SwapChainDestructionCallbackContextTest.*` (post-deletion
  dispatch is a no-op, alive-dispatch keeps today's FSR FG behavior, unregister path, 64-iteration in-flight drain race)
  plus source-text test `SwapChainProbeLifetimeTest.DestructionCallbackContextReplacesRawWrapperPData` (fails on pre-fix
  code). Known remaining exposure, out of scope: dynamic DLL unload (FreeLibrary while the game runs) still leaves DXGI
  calling unmapped callback code - unregistering under loader lock is why shutdown skips cleanup.

### 2026-12-31 - BioShock (2007) x86 crash on startup fixed (`ID3DDestructionNotifier` missing `STDMETHODCALLTYPE`)

- Session `20261231_165332` (`bioshock.exe` x86, DX10 mode): `0xC0000005` WRITE AV in `ntdll!RtlAcquireSRWLockExclusive+0x12` at
  `CWrapDXGISwapChain::DestructionCallback+0x1c` (`0x720af67c`).
- Root cause: `hook/wrappers/dxgi_swapchain_wrap_lifetime.cpp` declared local `struct ID3DDestructionNotifier : public IUnknown` without
  `STDMETHODCALLTYPE` in both `RegisterDestructionCallback()` and `~CWrapDXGISwapChain()`. Once `13b8bc7ed` fixed `kDestructionNotifierGuid`,
  `QueryInterface` succeeded and the x86 `__thiscall` mismatch passed `DestructionCallback` at `[esp+4]` where `dxgi.dll` expected `this`.
- Fixed by sharing a single `ID3DDestructionNotifierLocal` with `STDMETHODCALLTYPE` (plus null-check on `pNotifier` and failure logging), and
  added `SwapChainProbeLifetimeTest.DestructionNotifierUsesStdcallAbi`. Audit confirmed `dx11_pre_third_party_capture.cpp` and
  `dx12_pre_third_party_capture.cpp` already had `STDMETHODCALLTYPE`.

### 2026-12-31 - Sensor read times in the Web UI, a page that did not load, the desktop indicator's default

- Overlay > Sensors > "Sensor read times" shows how long every sensor takes: `overlay-host-telemetry.md`, "Read times". Not yet seen with a
  running game or on real sensors.
- "The page could not load": one script had not arrived. Seen in 1 of 316 test loads as `ERR_NO_BUFFER_SPACE`; which file it was for the user is not
  known, the old version logged nothing. The page now asks again and reports it as `[WebUI.Page]` (`webui.md`).
- The desktop indicator is off by default, and switching it off now also stops its thread (`pseudo-overlay.md`). Existing config files keep their value.
