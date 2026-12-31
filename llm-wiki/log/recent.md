# llm-wiki Log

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
- Applied at every audited wrapped-output -> real-DXGI path: swapchain `SetFullscreenState`; all 9 `pRestrictToOutput`
  forwards in `dxgi_factory_wrap.cpp`; dx11 `DetourCreateSwapChainForHwnd`; dx12 entry/global/deep
  `CreateSwapChainForHwnd` detours (top-of-function unwrap covers all downstream forwards incl. E_ACCESSDENIED retries);
  `vulkan_dxgi_fifo_present.cpp` factory body detours; Streamline bridge `HookedDlssgSetFullscreenStatePre/Post`.
- Audited and left: `GetFullscreenState`/`GetContainingOutput`/`GetRestrictToOutput` return REAL outputs to the game
  (real->game direction, safe to pass back); `scanout_stall_report` only QIs/releases its output; CE-internal creates
  pass null outputs; `CWrapDXGIOutput` methods forwarding `pConcernedDevice`/`pDevice` are the device bug class
  (pre-existing, separate pass). Residual: a game holding a real chain (FG bypass) plus a wrapped output calling
  SetFullscreenState directly on the real chain has no CE hop to sanitize (no such detour exists); only the Streamline
  bridge covers that chain under DLSS-G.
- Verification: NO build/test run per this loop's user policy; correctness by code reading and hand-traced refcounting.
  `tests/test_dxgi_output_unwrap.cpp` adds DeWrap behavior tests (identity, net-zero refs, idempotence, marker QI
  balance, foreign refusal) plus source-text wiring assertions per site; hand-traced to fail before the fix and pass
  with it. The orchestrator runs the one build after review greenlight. recent.md sits at the ~230-line rotation
  threshold - rotate on the next pass.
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

### 2026-12-27 - Five findings of a review of the commits of 2026-12-27 (branch `fix/december-27-review-findings`)

- All five held against the code. **Written without a build, lint or test run; all of it is still owed, and so is hardware.**
- Inject prewarm opened the output from the warm-up frame's description. It now gets the frame (`VideoFrameSubmissionDesc`), prepares
  encoder and shaders, and opens the output only after `ResolveFrameInput` and `WaitForFrameFence`. `AwaitingFrame`: the next warm-up
  frame is asked. Moving the header write to the first encode was rejected: it costs ~27 ms on a share, in front of tick 1.
- Screenshot requests: number, status and result are one atomic value (`screenshot_request.h`), ABI 95. A first version with a
  `Cancelling` status and ownership through the number still let the hook's completion and its worker write past it. A second one
  let a D3D12 path that had not claimed the request end that of the path that had (`Busy` while its readback ran).
- `SpeakingSwapchain::PublishIfSpeaking` / `Ended(withdraw)`: end plus withdrawal is one step for a publisher. The Vulkan layer had
  the same gap as DXGI (`LayerIPC_SwapchainDestroyed`) and uses the same calls.
- One window, two known sizes: two pictures only if the colours contradict as well, for the captured window and the source alike.
  Size alone (the first version, captured window only) would split a back buffer that a translation scales.
- `SdrWhiteLevel`: an answer counts only for the display selection it was asked under.

### 2026-12-27 - Nine findings of a review of everything since 0.1.7169 (branch `fix/release-review-findings`)

- All nine held against the code. **Written without a build or a test run; both are still owed, and so is hardware.**
- Hook batch: indices into `g_hooks` are held while a batch prepares, so nothing may be erased until its end.
  `DropRecordOfDepartedImageLocked` runs before it. Regression: `FlowInlineHookReload`.
- Recording recovery: an existence check whose error reads as "no" is no check. Opening the spool decides.
- Frame fence: the producer's raw handle value was opened in the encoder's process after a failed duplication. Removed.
- WGC: frames that arrive while the display is asked for its HDR mode wait in the queue (`WaitingFrames`) instead of
  being dropped. The review proposed to keep the newest; all are kept, since the question comes every two seconds.
- Audio stop: a track without a capture of its own is polled while it holds a packet back (`pendingEpochPackets`).
- Renderer reports: one sequence number per window for all games; `DXGI_PRESENT_TEST` is not counted as a present.
- HDR reports: a windowless swapchain matches only by a known size. An unknown size (0) was a wildcard, and so was every
  size below 4096 pixels. Windows of one captured root are still one picture unless their known sizes differ.
- Thumbnail Refresh: `AgentRefusalCode::NotStarted` tells the route to repeat the flag.
- Second review of the WGC part: the first version gave a waiting frame up for any failed copy, also for one the budget
  had refused, judged the frame twice and could not reach the frames of the running callback. See `wgc-capture.md`.

### 2026-12-27 - A reloaded DLL at its old address was never hooked again (overlay gone after HDR on)

- Session `20261227_195808` (0.1.7876, Horizon Zero Dawn Remastered, Streamline replaced by 2.14.16 through the DLL override, 1.x bridge
  inactive). HDR on in the menu recreated the DLSS-G chain with FG off: one draw, then `no exact queue-ownership proof` until FG resumed 7 s later.
- `sl.dlss_g.dll` was loaded, unloaded and loaded again at the same base within 10 ms. `InlineHook` kept the first image's record and
  refused the second (`Identical install request already owned by CE ... live=0`). Without `slHookSwapChainDestroyed`,
  `IsDlssgCreatingSwapchain` knew no plugin, the registry had no presenter for the chain and `ArmStreamlineNormalRender` refused in silence.
  The unload order (GTA) had lost its destroy callback the same way.
- Now the loader notification marks hooked addresses of an unloaded image (`InlineHook::NoteImageUnloaded`, `departed_hook_targets.h`) and
  the next install there drops the old record, for every hook family. It stays when CE's bytes are still live or the entry carries a foreign
  jump: an unload can be reported for an image that stays mapped. Deep hooks still need `ForgetUnloadedDeepHook`.
  The plugin image is remembered apart from its hook, and a refused arming logs `[STREAMLINE NORMAL] not armed`.
  Regression: `FlowDLSSUnloadOrder.ChainsOfAReloadedPluginKeepTheOverlayWhileFrameGenerationIsOff` (failed at frame 1 before the fix).
- **Crash while moving HDR sliders: not on CE's stack.** `HorizonZeroDawnRemastered.exe+0x11F481E`, `call [rax+50h]` with rax=0:
  `ID3D12Resource::GetDesc` on the HUD-less texture in the game's own tag list, already freed. The recorded stack has no CE frame and reaches the
  thread start; CE holds no reference on 2.x tags. Whether the replaced Streamline files play a part is open.
- CE wrote no dump: the game's crash reporter calls `ExitProcess(0)`. Exit code 0 now counts when the thread is inside Windows'
  `UnhandledExceptionFilter`; a catch block that ends in exit(0) still does not.
- Confirmed on hardware here: `slReflexSetMarker` latency (`source=Reflex/PCL markers`, 37.6 ms). The overlay and dump fixes: **no hardware run yet.**

### 2026-12-27 - Horizon Zero Dawn Remastered: overlay gone after DLSS FG off, latency only estimated

- Session `dlssfgdisappear` (0.1.7874, Streamline 2.2.1, Steam overlay). Both were CE's bugs.
- **Overlay:** 24 s after DLSS FG off the game dropped its chain, unloaded DLSS-G (`not-deferred reason=no-live-chain`) and created
  the next chain through `sl.interposer.dll` on a new queue. CE took the interposer on the stack for a Streamline handoff. The
  presenter registry rightly said `application`, so `ArmStreamlineNormalRender` refused it: one prewarmed draw, then `no exact
  queue-ownership proof` on every Present. Now `IsGameSwapchainCreatePassedOnByStreamline` (DLSS-G unloaded, its plugin not on the
  stack, no FidelityFX creator) makes such a create the game's, and the normal return after an explicit DLSS OFF handles it.
  Regression: `FlowDLSSUnloadOrder.TheGamesChainAfterTheUnloadKeepsTheOverlay`.
- **Latency:** `slPCLSetMarker` does not exist in 2.2.1 (result 31); the game asked for `slReflexSetMarker`, which CE only logged as
  unhandled. Regression: `FlowDLSS.Markers*`.
- Found on the way: `NvAPI_D3D_GetLatency` held 64 valid frames all along, in Unix-epoch microseconds. Its newest marker was 7 to
  52 ms ahead of the log clock in four sessions, so converting it with the system time would give wrong latencies. The probe line
  now says `qpcClock=`. Open: games that send markers to NVAPI directly need `NvAPI_D3D_SetLatencyMarker` observed instead.
- **No hardware run yet.**
