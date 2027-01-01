# llm-wiki Log Archive: 2026-12-31 (PR #32 review rounds and earlier same-day entries)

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
