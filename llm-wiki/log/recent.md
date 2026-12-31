# llm-wiki Log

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
  `IsProcessTerminating()` (main.cpp: true only on DllMain DLL_PROCESS_DETACH, lpReserved!=NULL). Audit: all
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

### 2026-12-30 - GPU power missing on a GTX 1050 Ti; the library's NVIDIA update is expensive

- Tester log `20261230_111849`: NVML refuses power and the library asks NVML too, while RTSS uses NVAPI's power monitor. That is now CE's fallback; unconfirmed on his card.
- One wanted GPU value ran all of the library's driver calls every second. Single NVIDIA cards are now read natively, only what is switched on:
  `overlay-host-telemetry.md`, "NVIDIA values without the library". RTX 50 hotspot without the library's GPU part is untested on hardware.

### 2026-12-30 - Dead Space (2023) crashes 7 s after launch: cause open, no fix made

- Tester session `20261230_185427` (0.1.7170, DX12, Streamline 1.x, Steam overlay and RTSS loaded): access violation in the game's job thread
  at `Dead Space.exe+0x13EBC2C`, about 1.4 s after the first Present. No CE frame in the unwound chain. The module loads on that thread at
  18:54:43.87 are later than the fault (`ageMs=2157` at 45.601), so they are its aftermath.
- Decoded from the dump: `field = layout + 0x20 + id * 32` with `id=0xFAE30526`. The layout is `JointModifySet`, whose ids are 0-15. The lookup is right,
  its input is garbage. The caller (`+0x1051BC4C`) lies in the executable's 320 MB RWX `.00cfg` section, which is the copy protection's code.
- Not shown to be CE: the difference to a valid id matches no add/sub/xor of original and patched bytes of the 38 logged inline-hook entries.
  Not ruled out: CE's 15 import-table patches in the executable's `.sxdata` (`RVA 0x19F1A000`), `ntdll` fatal/`LdrLoadDll` inline hooks, combinations of values, RTSS, Steam, or the game alone.
- Diagnostic fixes landed: `FaultNeighborhoodCollector::Collect` now preserves `RSP`-proximity order (`ExtractStackCandidatePointers` in `common/crash/fault_neighborhood_policy.h`) so immediate callers like `[rsp+0x28]` are not evicted by lower-address outer frames; added opt-in zero-overhead `hook_diag_isolate.txt` / `CE_HOOK_ISOLATE` (`hook/runtime/hook_diag_isolate*.h`) with `safe_probe`, `minimal_dx12`, and `dormant` presets for one-build tester bisection.
- Next: tester run with `Dead Space.exe: safe_probe` (and `dormant` if it still crashes), plus baseline check with CE closed / without RTSS. Do not alter default hooking before that.

### 2026-12-30 - Settings for the local cache

- `[Output] local_cache` / `local_cache_dir` with Web UI rows. The switch covers a slow destination only; a lost one is always bridged. A spool
  outside the usual folder leaves a note for recovery: `recording-output-paths.md`, "Slow and lost destinations". Pending on hardware.

### 2026-12-30 - A network share that stalled for nine minutes ruined a recording

- `20261230_040042` r0002: 30% repeats, 20.5 s behind, encoder idle. The spool only started when a write failed. Now the destination has its
  own thread, 64 MB of memory and then the local spool, which is emptied while recording: `recording-output-paths.md`, "Slow and lost destinations".
- The byte budget dropped 95% of the fresh frames and saved 10% of the bytes, because VBR spent them on the rest. It now lowers
  the bitrate and keeps every frame (user decision), and capacity is an average: `cfr-capture-sync.md`, "Mux writer byte budget". Pending on hardware.

### 2026-12-30 - NVENC VBR no longer saves up quiet parts without limit

- Fortnite session `20261230_015641` was healthy, but 128 s of black were followed by 4.5 minutes at 195 of 200 Mbps (average 125).
  NVENC balances the average over the whole session; same with all three codecs. Details: `nvenc-bitrate-reserve.md`.
- `EncoderBitrateReserve` and FFmpeg patch 0013: a new start of the rate control at a due keyframe. A first version that lowered the
  average starved the first frames of the next scene and was dropped. Game run on 0.1.7887 good; AMF and Quick Sync not looked at.

### 2026-12-28 - Sensor library refused when marked as downloaded

- Tester (0.1.7169 portable, GTX 1050 Ti, Windows 10): no CPU temperature/power, GPU power/voltage. `sensors.log`: `Bridge reported
  LibraryLoadFailed`, exit code 2, 0.5 s after launch, elevated. The log had no error code, so the mark is the likely cause, not a
  proven one; a marked copy reproduces it (`0x80131515`).
- Fixed: `Assembly.UnsafeLoadFrom`, and the token carries the exception's HRESULT (`overlay-host-telemetry.md`).
- That card also refuses NVML's power query (`metrics=0xc2`). LibreHardwareMonitor asks the same call, so GPU power probably stays blank.
