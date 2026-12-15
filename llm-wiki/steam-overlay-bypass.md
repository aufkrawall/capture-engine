# Non-SL Steam Overlay Bypass (Strange Brigade DX12 Fix)

Last cross-checked: 2026-12-15 (split out of `dx12-overlay-third-party-coexistence.md` at the 800-line
ceiling; the entries below are the build-by-build record, newest first, and the code is the authority).

What CE does on DX12 when a non-Streamline Steam overlay is loaded, and why. The coexistence rules the
bypass operates under - foreign chain ownership, stack-originator identity, never entering a foreign
handler that is not initialized - stay in
[dx12-overlay-third-party-coexistence.md](dx12-overlay-third-party-coexistence.md). Present-chain
topology in general: [present-interposers.md](present-interposers.md).

## Build 0.1.3612/0.1.3613 — Dynamic Steam null callback slot recovery

- **Inputs**:
  - Strange Brigade DX12 `installed/captureengine/logs/20260531_141812_strangebrigadedx12crash` crashed on the second Steam E9 path after the one-time init had already patched the older `steam+0x1621d8` slot. cdb disassembly showed `OverlayHookD3D3+0x13e3f` loading a NULL function pointer from `steam+0x162200` and calling it with the `Present(swapchain, sync, flags)` signature.
  - Talos `installed/captureengine/logs/20260531_141924_talossteamoverlaydoesnotwork` did not crash, but the Steam overlay never appeared. The log showed the first guarded Steam call patching the legacy slot to CE's dummy callback, then every later frame skipped Steam because the slot was "not a real renderer".
- **Root cause**: Treating the older hardcoded Steam slot as the only relevant callback was stale. Also, patching a Present-shaped Steam slot to a no-op avoids a NULL crash but prevents Steam from chaining to the real Present path, so later policy sees only CE's dummy and bypasses Steam forever.
- **Fix**: `SteamOverlayInitVehHandler` now resolves the exact faulting Steam global slot from the call-site bytes, patches NULL slots to CE's DXGI bypass Present when available, and retries the call. The non-Streamline steady Steam E9 path is now protected by the same scoped recovery guard, not just the first init call. The no-op dummy remains only as a last fallback when no bypass trampoline exists.
- **Validation**: `python build.py --skip-updates` passed with build `0.1.3612`; `python build.py --no-build --run-tests --skip-updates` passed 830 tests with metadata `0.1.3613`. Fresh manual Strange Brigade and Talos Steam-overlay validation is still needed.
- **Source anchors**: `hook/present/dxgi_shared.cpp`, `hook/present/dxgi_shared.h`, `tests/test_dxgi_shared.cpp`, `installed/captureengine/logs/20260531_141812_strangebrigadedx12crash`, `installed/captureengine/logs/20260531_141924_talossteamoverlaydoesnotwork`.

## Build 0.1.2904 — Force bypass for non-SL Steam overlay
- When Steam overlay is loaded without Streamline or NvPresent (e.g. Strange Brigade DX12), `ShouldForceSteamDX12BypassForState` returns `true`. This routes `CallOriginalPresent` through the bypass trampoline instead of calling `oPresent` (dxgi!Present with Steam's E9 JMP), which would re-enter Steam's overlay handler and crash because `vtable[8] = DetourPresent`.
- A safety net in `CallOriginalPresent` fallback path also handles this case directly: when `!slLoaded && presentBypass && IsSteamOverlayModule`, the bypass trampoline is used.
- Source anchors: `hook/present/dxgi_shared.h:239-244`, `hook/present/dxgi_shared.cpp:3111-3128`.
- Regression test: `SteamDX12BypassForNonSLSteamOverlay` in `tests/test_dxgi_shared.cpp`.

## Build 0.1.2906 — Fix: don't invoke Steam overlay hook from forced-bypass path without Streamline
- **Problem**: `CallOriginalPresent`'s forced-bypass block (line 3035) called `TryInvokeGuardedExternalSteamOverlayPresent` for ALL cases where `ShouldForceSteamDX12Bypass` returned true, including the non-Steam-overlay-without-Streamline scenario. But Steam's overlay handler crashes when invoked without Streamline on the stack because:
  - CE uses vtable hooking (vtable[8] = `DetourPresent`)
  - Steam's handler tries to find the "next" real Present by reading vtable[8]
  - Gets `DetourPresent` → can't resolve a valid handler → calls through NULL → RIP=0
- **Fix at that time**: Added `if (slLoaded)` around `TryInvokeGuardedExternalSteamOverlayPresent` in `CallOriginalPresent`. The old claim that a Streamline-stack guard alone made direct invocation safe is superseded: current code also requires the verified source Present thread and bypasses runtime workers.
- Also added improved debug logging: explicit "skipping Steam overlay invoke" log and updated "forcing DXGI bypass" log to include `slLoaded` state.
- **Source anchors**: `hook/present/dxgi_shared.cpp:3035-3055` (call-site fix with `slLoaded` guard + logging), `tests/test_dxgi_shared.cpp` (regression test `StrangeBrigadeSteamOverlayCrashWithoutStreamline`).
- **Edge cases covered**: (a) NvPresent loaded without Streamline also benefits from the same fix, (b) no bypass trampoline case unchanged (fundamental failure), (c) inline hook path (trampoline exists) unchanged.

## Build 0.1.2920 — Missing VirtualProtect around vtable[8]/[22] fixup (Strange Brigade crash regression)

- **Problem**: Strange Brigade DX12 with Steam overlay (no Streamline/FG) crashes on first Present with `0xC0000005` (AV-WRITE) at `vtable[8]`. The game never renders, CE overlay never appears.
- **Root cause**: The vtable[8]/[22] fixup code introduced in build 0.1.2908 writes to the swapchain vtable **without `VirtualProtect`**. CE's `InstallPresentInlineHooks` made the vtable writable, wrote hooks (`DetourPresent`/`DetourPresent1`), then restored the page to read-only. When the fixup code later writes `oPresentBypass` to vtable[8], it crashes on the read-only page. Every other vtable write site in the file uses `VirtualProtect`.
- **Fix** (`hook/present/dxgi_shared.cpp`):
  1. `CallOriginalPresent` (lines 3077-3086): Wrap vtable[8] save/write/restore with `VirtualProtect(PAGE_READWRITE)`/restore. If `VirtualProtect` fails, fall through to bypass trampoline.
  2. `CallOriginalPresent1` (lines 3263-3274): Same for vtable[22].
- **Regression test**: `CallOriginalPresentVtableFixupRequiresVirtualProtect` in `tests/test_dxgi_shared.cpp` validates the pattern on a read-only simulated vtable page.
- **Source anchors**: `hook/present/dxgi_shared.cpp:3076-3102`, `:3268-3297`, `tests/test_dxgi_shared.cpp:2536-2619`.
- **Stale-risk**: Low. VirtualProtect pattern matches all other vtable write sites; regression test catches removal.

## Build 0.1.5914 — locked slot reads fault on the read-only class vftable (20260811_192706 crash fallout)

- **Problem**: Session `logs/20260811_192706` (build 0.1.5914): all CE crash
  dumps (`dx12_fg_switch_test.exe` twice, Talos) plus the UE external minidump
  die identically at `RepairVTableHooksIfNeeded::<lambda0>` — `lock cmpxchg
  [rdx],r15` (0xC0000005 AV-WRITE) on `dxgi!CDXGISwapChain`'s class vftable
  inside the dxgi image (read-only `.rdata`). The game stack runs
  `sl_dlss_g!DllMain → DetourCreateSwapChainGlobal →
  RefreshPresentHooksForRealSwapchain → RepairVTableHooksIfNeeded`.
- **Root cause**: commit e9fa1341 replaced plain slot observations with
  `InterlockedCompareExchangePointer(slot, nullptr, nullptr)`.
  `lock cmpxchg` requires WRITE access even when only the result is used as a
  read, so it faults on the read-only class vftable between VirtualProtect
  windows — the same invariant family as the 0.1.2920 incident, now violated
  on the observation path. The same latent pattern was introduced in
  `DetachOwnedVTableSlot` and the Steam phase-A vtable[8] save in
  `CallOriginalPresent` (`dxgi_shared_original.cpp`).
- **Fix** (`hook/present/dxgi_shared_hooks_present.cpp`,
  `hook/present/dxgi_shared_original.cpp`): slot observation is a plain
  volatile read again in `repairRestoredSlot`, `DetachOwnedVTableSlot`, and
  the Steam vtable save. Atomic compare-exchange writes stay inside the
  existing VirtualProtect regions; CAS still preserves a concurrent foreign
  replacement.
- **Invariant**: never run a locked operation (cmpxchg/exchange) on a DXGI
  class-vftable slot outside a VirtualProtect(PAGE_READWRITE) region — a
  locked op is a write even when its result is discarded. Observation = plain
  volatile read; mutation = VirtualProtect + CAS + restore.
- **Regression test**: `tests/test_dxgi_shared_part13.cpp`
  (`DXGISharedVTableRepairTest.RepairReclaimsRestoredSlotsOnReadOnlyClassVftable`
  and `DetachRestoresOwnedSlotsOnReadOnlyClassVftable`) runs both paths
  against a VirtualAlloc'd fake vtable locked to PAGE_READONLY; pre-fix the
  unit suite exits 0xC0000005, post-fix both tests pass.
- **Stale-risk**: Low. The invariant is enforced by the regression tests; the
  0.1.2920 and 0.1.5914 incidents both stem from forgetting that the class
  vftable page is read-only outside repair/detach windows.

## Build 0.1.5917 — external-chain trampoline transport runs under the Steam NULL-callback guard (20260811_195131)

- **Problem**: Talos session `logs/20260811_195131` (build 0.1.5914): starting
  with DLSS FG active works, but switching DLSS FG -> FSR FG crashes on the
  fresh FSR swapchain. `hook_debug.log` shows CE's inline-hook trampoline
  (`S:3860 trampoline path=...`) calling straight into Steam's chain, and the
  install-time external `E9` (preserved `dxgi!Present` entry jump) is intact.
  When CE prepends over an external overlay's `E9`/`FF25` entry, the trampoline
  does not hold original code bytes - it re-issues the foreign entry jump, so
  `CallOriginalPresent`'s bare trampoline fast-path re-enters
  `gameoverlayrenderer64!OverlayHookD3D3`. On the fresh FSR swapchain Steam's
  lazy NULL rendering callback faults there with no VEH recovery active - the
  one Steam transport that had never been guarded.
- **Fix** (`hook/present/dxgi_shared_steam.cpp`, `dxgi_shared_original.cpp`,
  `dxgi_shared_internal.h`):
  1. `TrampolineChainsToExternalOverlay(trampoline, externalHook)` recognizes
     an `E9` or x64 `FF25` entry jump at the trampoline start and either
     matches the preserved external hook target
     (`dxgi_shared_g_externalOverlayPresentHook`) or, without a preserved
     target (Present1), accepts any chain target outside the dxgi image -
     the same rule as install-time external-jump detection.
  2. `IsSteamExternalChainTrampoline(...)` gates that to D3D12 swapchains with
     the Steam overlay module loaded.
  3. In `CallOriginalPresent`, that transport now runs under
     `TryInvokeGuardedExternalSteamOverlayPresent` (NULL-callback VEH +
     proactive slot patch + source-thread provenance, same as every other
     Steam invoke) and fails closed to the clean DXGI bypass. During shutdown
     (no VEH recovery) the bypass is used directly.
  4. `CallOriginalPresent1` has no Present1-specific guard, so a Steam-chain
     Present1 trampoline uses the clean Present1 bypass, falling back to the
     guarded Present transport.
- **Invariant**: no Steam transport may run bare. Every path that can
  re-enter Steam's hook chain must carry the NULL-callback VEH guard or use
  the clean bypass - including the inline-hook trampoline when CE prepended
  over Steam's entry jump.
- **Regression tests**: `tests/test_dxgi_shared_part13.cpp`
  (`DXGISharedSteamTrampolineChainTest`: FF25/E9 chain matching, generic
  foreign-target mode, clean-trampoline and null-argument rejection);
  `tests/test_dxgi_shared_part11.cpp` source-order guard
  (`SteamExternalChainTrampolineNeverCalledBareBeforeGuardedTransport`).
- **Stale-risk**: Low-Medium. The trampoline layout is CE-owned and the
  install-time detection rule is shared, but Steam builds keep moving; the
  VEH guard remains the backstop for unknown slot/build shapes.

## Build 0.1.5921 — the dedicated overlay queue is disabled for NVIDIA DLSS FG in every detection state (late-inject Alt+Tab crash 20260811_214252)

- **Problem**: Talos session `logs/20260811_214252` (build 0.1.5919):
  CaptureEngine was started while Talos was already running with DLSS FG
  suspended; Alt+Tabbing back into the game resumed DLSS FG and the game
  crashed. UE log: `Streamline/DLSSG present failed ... DXGI_ERROR_DEVICE_REMOVED
  with Reason: 887A002B` immediately after `Engaging WAR4639162`; the UE
  minidump stack ends in `sl.dlss_g` raising `STATUS_FATAL_APP_EXIT`.
- **Root cause**: late injection loads `capture_hook_x64.dll` after
  `sl.dlssg`/`sl.interposer` already exist, so CE never hooks their exports:
  `g_StreamlineFGRunning` stays false and the runtime-ownership latch never
  fires (`slFG=0`, `ownership=0` in the FG-transition log). The FG planner
  still classifies `DLSS_FG` through the NVNGX `CreateFeature` hook, so at FG
  resume `EnsureDedicatedOverlayQueueForFGCompat` saw "FG active" with no
  dedicated queue and forced a sync reinit. The warm overlay backend records
  normal-route command lists that draw DIRECTLY to the swapchain backbuffer;
  the first submit of such a list on the dedicated (non-owning) queue returns
  `DXGI_ERROR_ACCESS_DENIED (0x887A002B)` and removes the device - the exact
  failure mode documented in `overlay_compat_detail/routing_policy.h`
  (`logs/20260606_153428`). Healthy startup sessions never hit it because at
  DLSS activation at least one of the Streamline/runtime-owned latches is
  present and `ShouldUseDedicatedOverlayQueue()` already returned false.
- **Fix**:
  1. `ShouldDisableDedicatedOverlayQueueForNvidiaFrameGeneration(streamlineFGRunning,
     runtimeMode)` (new predicate in `fg_metrics_and_transitions.h`) disables
     the dedicated queue when the Streamline latch is set OR the planner
     runtime mode is `kDLSSFG`; `ShouldUseDedicatedOverlayQueue()` now uses it.
     The FG-resume reinit therefore stays single-queue on the live present
     queue exactly like the healthy startup paths, and the overlay keeps
     drawing through the transition (no reinit, no blank).
  2. Defense in depth: `ShouldUseDedicatedQueueForOverlaySubmit(...)` reserves
     the dedicated queue for pure-offscreen lists. `SubmitOverlayDraw` always
     passes `recordedListTouchesBackbuffer=true` (the ProcessFrame list draws
     or copies the backbuffer in every route), and `SubmitOverlayCommandList`
     gained a `listTouchesBackbuffer` parameter (only caller: startup resource
     priming, which is font-texture upload only and passes false). A future
     policy state that again allows the dedicated queue cannot resurrect the
     device removal because the submit sites fail closed to the game queue.
- **Non-regression**: games without FG never enabled the dedicated queue
  (`actualFGActive=false`); FSR FG and healthy DLSS FG were already disabled
  through `fsrFGActive`/runtime-ownership/Streamline latches. The retained
  session history shows the dedicated queue was created only in the crashing
  session.
- **Regression tests**: `tests/test_dxgi_shared_part14.cpp`
  (`DedicatedOverlayQueueDisabledForNvidiaDLSSFrameGeneration`,
  `DedicatedOverlayQueueSubmitRequiresOffscreenList`,
  `DedicatedOverlayQueueSubmitGuardsBackbufferLists` source invariant).
- **Stale-risk**: Low. The invariant is enforced by unit tests; the remaining
  risk is a future FG runtime that changes the swapchain queue-association
  rules, which the submit-time guard would surface as a forced game-queue
  fallback with a rate-limited `Dedicated overlay queue bypassed for
  backbuffer-touching ... submit` log.

## Build 0.1.5922 — route late-inject DLSS-FG overlay submits to the swapchain-owning queue (20260811_221202)

- **Problem**: session `logs/20260811_221202` (build 0.1.5921) still crashed
  with the identical UE fatal (`Streamline/DLSSG present failed ... Reason:
  887A002B`) although the 0.1.5921 dedicated-queue guard was active and logged
  `Dedicated overlay queue disabled for NVIDIA DLSS FG`. The `FG overlay
  SUBMIT #1` went to `gameQ=1` (the game queue) on `000001958621A0C0` and
  still removed the device - the dedicated queue was NOT the trigger.
- **Corrected root cause**: `0x887A002B` is `DXGI_ERROR_ACCESS_DENIED`
  (verified against the Windows SDK `winerror.h`): the swapchain backbuffer
  may only be drawn from the queue the swapchain was created with. Talos uses
  separate render/present DIRECT queues; at DLSS-FG resume the game's ECL
  traffic moves to the DLSS-G render queue (`g_CommandQueue` flips away from
  `origGame`, the swapchain owner). With the Streamline latch missing under
  late injection, `DecideSwapchainOverlayRouting` fell through all FG branches
  to the generic fallback (`scQueue ?: last ECL queue`) and submitted the
  overlay's backbuffer-drawing list on the render queue. The SL-latched
  healthy path routes pure DLSS to `origGame` (`kUseStreamlineOriginalQueue`),
  which is why startup injection and the retained healthy sessions never hit
  this.
- **Fix**: `DecideSwapchainOverlayRouting` gained `plannerDLSSFGActive`;
  `IsDLSSFrameGenerationActive()` (planner `kDLSSFG`) is passed by both call
  sites (`dx12_hook_process_session_stage2_swapchain_queue.cpp` ProcessFrame queue resolution
  and `dx12_hook_overlay.cpp` InitOverlaySync backend selection), and the two
  Streamline branches (`hadFSRFGPhase` and pure-DLSS) treat planner-classified
  DLSS exactly like the SL latch. The late-inject FG-resume draw therefore
  lands on `origGame` (the swapchain owner) instead of the DLSS-G render
  queue. Non-FG, FSR, and SL-latched routing is unchanged (parameter defaults
  to false; all other branches untouched).
- **Non-regression**: games without FG never enter the new branches
  (`plannerDLSSFGActive=false`); the dedicated-queue guards from 0.1.5921
  remain as defense-in-depth; Steam transport rules are untouched.
- **Regression tests**: `DX12SwapchainOverlayRoutingTreatsPlannerDLSSLikeStreamlineLatch`
  in `tests/test_dxgi_shared_part3.cpp` (planner-DLSS-without-latch routes to
  `kUseStreamlineOriginalQueue`; non-DLSS state still falls through to normal
  routing; the SL latch still dominates).
- **Stale-risk**: Low-Medium. The routing decision is covered by unit tests,
  but queue-ownership shape can differ per engine; the `ProcessFrame queue=`
  diagnostic with `path=origGame` during DLSS FG plus a healthy
  `devRemoved=0x00000000` on `FG overlay SUBMIT` is the runtime proof to watch
  in Talos late-inject validation.

## Build 0.1.2908 (SUPERSEDED by 0.1.2922) — Steam overlay visible: invoke directly with vtable[8] fixup (non-SL case)
- **Problem**: The 0.1.2906 fix prevented the crash but also made Steam overlay permanently invisible in the non-Streamline case. The bypass trampoline jumped over Steam's E9 JMP entirely.
- **Original fix** (`hook/present/dxgi_shared.cpp`): In `CallOriginalPresent`'s forced-bypass block, when `slLoaded=0`, invoke Steam's overlay handler directly with vtable[8] fixup:
  1. Save vtable[8], set it to the bypass trampoline (valid forwarding target)
  2. Increment `s_externalOverlayPresentInvokeDepth` (activates recursion guard)
  3. Call `g_externalOverlayPresentHook` directly
  4. Restore vtable[8], decrement depth
  5. Return Steam's HRESULT
- **WHY SUPERSEDED**: The vtable[8] fixup + direct Steam handler call approach incorrectly assumed Steam reads vtable[8] from the swapchain object at call time. In practice, Steam's OverlayHookD3D3 caches the "next" Present handler pointer INTERNALLY when its E9 JMP is first triggered through the natural dxgi!Present entry point. Since CE uses vtable hooking (bypassing Steam's E9 JMP on dxgi!Present), the cached pointer was never initialized and remained NULL → RIP=0 crash on first Present even with the vtable[8] fixup. Replaced by oPresent (E9 JMP) routing in build 0.1.2922.
- **Source anchors**: Same files, superseded by 0.1.2922 code.
- **Stale-risk**: SUPERSEDED. Do not restore the vtable[8] fixup + direct Steam handler call approach.

## Build 0.1.2922 (SUPERSEDED by 0.1.2923) — Steam overlay via oPresent (E9 JMP) routing for non-SL Steam overlay (Strange Brigade DX12 fix)
- **Problem**: Strange Brigade DX12 with Steam overlay (no Streamline, no FG) crashed on first Present with `0xC0000005` (RIP=0) inside Steam's OverlayHookD3D3.
- **Root cause (superseded by 0.1.2923 analysis)**: The 0.1.2922 analysis incorrectly assumed Steam's OverlayHookD3D3 reads vtable[8] and successfully uses DetourPresent as a forwarding target. In reality, Steam lazily initializes its internal "next" Present handler on first E9 JMP entry by reading vtable[8], and the initialization VALIDATES the pointer — if it points to anything other than the real dxgi!Present (e.g. DetourPresent), Steam's validation fails and sets "next" = NULL → RIP=0 crash.
- **Fix**: Routing through `oPresent` (dxgi!Present with Steam's E9 JMP) with the expectation that Steam would initialize its internal pointer from vtable[8] (= DetourPresent) and call it back into DetourPresent's reentrancy guard.
- **WHY SUPERSEDED**: The 0.1.2922 approach crashes because Steam's OverlayHookD3D3 does NOT accept DetourPresent as a valid "next" handler during initialization. Steam reads vtable[8], finds DetourPresent, validation fails, sets "next" = NULL, and the crash occurs inside Steam's overlay code before any reentrancy guard can catch it. The oPresent → DetourPresent → reentrancy guard → bypass chain never completes because Steam's internal init fails immediately on first entry. Replaced by the one-time vtable unhook approach in build 0.1.2923.
- **Source anchors**: `hook/present/dxgi_shared.cpp:3063-3118` (original fix), `:3254-3304` (original Present1 fix).
- **Stale-risk**: SUPERSEDED. Do not restore the oPresent routing approach — it relies on an incorrect assumption about Steam's initialization mechanism.

## Build 0.1.2923 (SUPERSEDED by 0.1.2928) — One-time vtable[8] unhook for Steam DX12 overlay init (Strange Brigade DX12 fix — DID NOT WORK)
- **Problem**: Strange Brigade DX12 with Steam overlay active (no Streamline, no DLSS FG, no FSR FG) crashes on the first Present call with `0xC0000005` (RIP=0) inside Steam's OverlayHookD3D3.
- **Incorrect root cause (build 0.1.2923 analysis)**: Assumed Steam's OverlayHookD3D3 reads vtable[8] to find a "next" handler on first E9 JMP entry, and that DetourPresent fails validation → "next" = NULL → crash.
- **Fix that did NOT work**: Temporarily restored vtable[8] to dxgi!Present, called through E9 JMP, re-hooked. The fix IS executing (confirmed by hook_debug.log) but the crash STILL happens.
- **WHY SUPERSEDED**: cdb disassembly of the crash dump proved the crash is from a **NULL global function pointer** in Steam's overlay data section at RVA ~0x1621d8 in gameoverlayrenderer64.dll, NOT from reading vtable[8]. The instruction at `OverlayHookD3D3+0x1417f` loads `rax = qword ptr [VulkanSteamOverlayProcessCapturedFrame+0x9b378]` (rax = 0 = NULL) and calls `rax` without NULL check. This is an internal Steam overlay rendering callback that was never initialized. Replaced by temp swapchain pre-init in build 0.1.2928.
- **Stale-risk**: SUPERSEDED. The vtable[8] unhook approach alone does NOT fix the crash.

## Build 0.1.2928 (SUPERSEDED by 0.1.2930) — Pre-init Steam overlay on temp swapchain during hook installation (DID NOT WORK)
- **Problem**: Same as builds 0.1.2922/0.1.2923 — still crashing.
- **Root cause**: Same NULL global function pointer at RVA 0x1621d8.
- **Fix that did NOT work**: Called `vtable[8](pSwapChain, 0, 0)` on the detection temp swapchain BEFORE setting vtable[8] = DetourPresent.
- **WHY it didn't work**: The temp swapchain is 2×2 with a hidden window. Steam's OverlayHookD3D3 skips its rendering initialization path when the swapchain is not a "real" game swapchain (no visible window, no buffers). The callback at RVA 0x1621d8 remained NULL. The temp swapchain pre-init did initialize Steam's "next" handler but NOT the rendering callback.
- **Stale-risk**: SUPERSEDED. The temp swapchain pre-init alone is insufficient.

## Build 0.1.2930 — VEH-protected Steam overlay init on game swapchain (Strange Brigade DX12 fix)
- **Problem**: Same — Strange Brigade DX12 crashes on first Present with RIP=0 at `call rax` (RAX loaded from RVA 0x1621d8 = NULL).
- **Root cause** (confirmed by cdb disassembly of crash dump `crash_20260508_192218_047_pid8308_tid23364.dmp`):
  ```
  f11a533e  mov rax,qword ptr [VulkanSteamOverlayProcessCapturedFrame+0x9b378]  ; RAX = [base+0x1621d8] = 0
  f11a5345  mov r8d, ebp                                                          ; arg3 = flags
  f11a5348  mov edx, esi                                                          ; arg2 = 0
  f11a534a  mov rcx, r14                                                          ; arg1 = swapchain
  f11a534d  call rax                                                              ; call through NULL → crash
  ```
  - The NULL function pointer at RVA `0x1621d8` in gameoverlayrenderer64.dll is an internal Steam overlay rendering callback.
  - CE's vtable hook (vtable[8] = DetourPresent) prevents Steam's E9 JMP from ever firing on a real game swapchain, so the callback never gets initialized.
  - The temp swapchain pre-init (build 0.1.2928) doesn't fix this because Steam only initializes the callback when rendering on a real game swapchain with a visible window.
  - The vtable unhook safety net (build 0.1.2923, AttemptSteamDX12OverlayInit) also crashes because it calls through the E9 JMP which triggers Steam's overlay to try to render → NULL callback → crash.
- **Fix** (`hook/present/dxgi_shared.cpp`):
  1. Added `SteamDummyRenderingCallback` — a no-op callback that returns `S_OK`, serving as a safe placeholder.
  2. Added `SteamOverlayInitVehHandler` — a VEH handler that catches the NULL callback crash (RIP=0, RAX=0, return address in gameoverlayrenderer64):
     - Identifies the crash by checking RIP=0, RAX=0, and return address inside gameoverlayrenderer64.dll
     - Patches the NULL pointer at RVA 0x1621d8 to `SteamDummyRenderingCallback`
     - Fixes the context: pops the stale return address from stack, sets RAX to the dummy, sets RIP back to the `call rax` instruction
     - Returns `EXCEPTION_CONTINUE_EXECUTION` so the `call rax` retries with a valid pointer
  3. Modified `AttemptSteamDX12OverlayInit` — wraps the `presentOriginal(pSwapChain, 0, 0)` call with VEH: installs `SteamOverlayInitVehHandler` before the call and removes it after.
  4. Updated comments in `InstallPresentInlineHooks` to note that the temp swapchain pre-init only initializes Steam's "next" handler, not the rendering callback (the VEH fix in AttemptSteamDX12OverlayInit handles the real problem).
- **How it works**:
  1. First non-SL Present call → `CallOriginalPresent` → `AttemptSteamDX12OverlayInit`
  2. vtable[8] restored to dxgi!Present
  3. VEH handler installed
  4. Called through E9 JMP (`presentOriginal`) → Steam fires → hits NULL callback → crash
  5. VEH handler catches the crash, patches RVA 0x1621d8 to `SteamDummyRenderingCallback`, retries
  6. `call rax` retries with valid pointer → dummy executes → returns S_OK → Steam continues
  7. Steam completes its overlay processing → Present returns to AttemptSteamDX12OverlayInit
  8. VEH handler removed, vtable[8] re-hooked to DetourPresent
  9. Subsequent frames route through E9 JMP normally — callback is no longer NULL (Steam may overwrite the dummy with its own function during the first E9 JMP entry, or the dummy stays as a safe no-op that prevents crashing)
- **Architecture support**: The VEH handler is compiled for both x64 and x86 (uses `#ifdef _WIN64` for Rip/Rax/Rsp vs Eip/Eax/Esp register names, and different Steam DLL names).
- **Source anchors**: `hook/present/dxgi_shared.cpp:305-381` (dummy callback + VEH handler), `:3236-3238` (VEH-wrapped call in AttemptSteamDX12OverlayInit).
- **Verification**: All 696 unit tests pass build 0.1.2930.
  8. Clean flow: DetourPresent → CallOriginalPresent → oPresent → Steam overlay → real Present. No re-entrancy into DetourPresent.
- **Why this is safe**:
  - One-time setup: The vtable unhook/re-hook happens only on the very first non-SL Steam overlay Present call
  - VirtualProtect is used for all vtable writes (matches existing pattern from all other vtable write sites)
  - If Steam's E9 JMP is NOT present (oPresent == dxgi!Present), the init call just calls real Present directly — no harm, no Steam overlay
  - `s_steamInitCrashed` flag provides crash-safe fallback: if init crashes (e.g. Steam overlay removed at runtime), subsequent calls use bypass trampoline
  - Thread safety: `s_steamDX12InitAttempted` is atomic. Only one thread performs the init. Other threads arriving during init wait for `s_steamDX12InitAttempted = true` and will use bypass if init crashed.
  - No re-entrancy into DetourPresent: after init, Steam's "next" handler points to real Present, not DetourPresent
  - No stack overflow: at most one level of reentrancy during the init phase (DetourPresent → CallOriginalPresent → init helper → oPresent → Steam → real Present → return)
- **Fallback**: If `AttemptSteamDX12OverlayInit()` crashes (Steam overlay removed or init fails silently), `s_steamInitCrashed = true` and all subsequent calls use bypass trampoline (Steam overlay not visible, but game doesn't crash).
- **Source anchors**: `hook/present/dxgi_shared.cpp` (AttemptSteamDX12OverlayInit, CallOriginalPresent init block), `tests/test_dxgi_shared.cpp` (SteamDX12InitVtableUnhookRestorePattern, SteamDX12InitVtableRehookFailureSafety).
- **Verification**: All unit tests pass. Regression tests cover the VirtualProtect unhook → call → re-hook pattern on read-only vtable pages (SteamDX12InitVtableUnhookRestorePattern) and safe behavior if re-hook fails (SteamDX12InitVtableRehookFailureSafety).

## Build 0.1.2948 — vtable[8] restore before Steam overlay invoke (Strange Brigade DX12)

- **Problem**: Build 0.1.2947 bypass-only confirmed working (game content + CE overlay, no Steam overlay). Need to re-enable Steam overlay without black screen.
- **New root cause hypothesis**: Steam's DX12 overlay handler (`gameoverlayrenderer64!OverlayHookD3D3`) may internally call `pSwapChain->Present()` as part of its hook chain protocol (e.g., post-overlay fence wait and Present sequencing). With vtable[8] = `DetourPresent` (CE's vtable hook), such internal Present calls re-enter CE → `CallOriginalPresent` → either explicit Steam invoke (recursive) or bypass trampoline. The bypass trampoline skips Steam's E9 JMP entirely, breaking Steam's expected "next" handler chain. Steam's overlay commands may be submitted but never properly sequenced with the Present call, leading to buffer corruption.
- **Fix**: Before invoking `TryInvokeGuardedExternalSteamOverlayPresent`, temporarily set vtable[8] back to the original `dxgi!Present` (which has Steam's E9 JMP). After Steam's handler returns, re-hook to `DetourPresent`. This ensures Steam's internal Present calls flow through the natural E9 JMP → Steam handler (re-entrant) → Steam's saved "next" → real Present body.
- **Invariant**: The vtable[8] restore/re-hook window is per-frame and microsecond-scale. If vtable[8] was modified by another component during Steam's handler execution, the re-hook is skipped (logged).
- **Fallback**: If `TryInvokeGuardedExternalSteamOverlayPresent` is declined (guard conditions not met), use bypass trampoline which preserves game content + CE overlay but disables Steam overlay.
- **Source anchors**: `hook/present/dxgi_shared.cpp:3507-3537` (Phase A: vtable restore), `3540-3562` (Phase B: Steam invoke), `3565-3601` (Phase C: vtable re-hook), `3608-3619` (Phase E: bypass fallback).
- **Pending test**: Strange Brigade DX12 with Steam overlay. Check all three outcomes: (1) all overlays visible, (2) bypass fallback with CE+game visible, (3) black screen (further analysis needed).

## Build 0.1.2960-2963 — ECL-hook-based deferred CE overlay submission (Strange Brigade DX12 black screen fix)

- **Problem**: ALL approaches to invoking Steam's DX12 overlay handler (E9 JMP, explicit invoke, vtable restore, Steam-only experimental) produce black game content. Build 0.1.2949 diagnostic logging confirmed Steam's handler ONLY submits an ECL to the game queue — no Present calls, no buffer modifications, no code byte changes. The hypothesis is that Steam's overlay ECL clears/overwrites the backbuffer, erasing both game content and CE's overlay ECL (submitted before Steam invoke via `ProcessFrame`).
- **The ECL-hook approach**: Defer CE overlay ECL submission to `DetourExecuteCommandLists`, which fires AFTER Steam's overlay ECL on the same queue. Queue order: [Steam ECL] [CE overlay ECL] [fence signal] [Present].
- **Implementation**:
  1. `g_deferOverlaySubmitToSteamECL` flag — set by `DetourPresent` for non-SL Steam path
  2. `g_steamDeferredOverlay` state struct — captures cmdList, allocIdx, eclQueue, pending
  3. `ProcessFrame` — when flag set, records overlay commands and closes list but skips ECL submission + fence signal (jumps to `skip_steam_deferred_fence_signal`)
  4. `SubmitSteamDeferredOverlay` — submits deferred ECL via `g_RealD3D12ECL` or `GetOriginalExecuteCommandLists` (per-queue original, avoids recursion into `DetourExecuteCommandLists`), signals fence
  5. `DetourExecuteCommandLists` — detects Steam overlay ECL via `IsSteamOverlayModulePath("gameoverlayrenderer")`, calls `SubmitSteamDeferredOverlay(pThis, "ecl_hook")` after original ECL completes
  6. `DetourPresent` — skip normal fence wait before Present when deferred; after `CallOriginalPresent`, submit fallback if still pending (Steam never called ECL), then wait fence, clear flag
  7. Non-hook build stubs in `dxgi_shared.cpp` — `ResolveDX12SetDeferOverlay`, `ResolveDX12SubmitSteamDeferredOverlay`, `ResolveDX12IsDeferOverlayPending` via `GetModuleHandleA`/`GetProcAddress`
- **Key design decisions**: Automatic (no env vars), non-SL only (`steamOverlayLoaded && !IsSLInterposerLoaded()`), `GetOriginalExecuteCommandLists` over vtable fallback, fallback safety for frames where Steam doesn't call ECL.
- **Diagnostic logging**: "non-SL Steam path — deferring overlay" with SyncInterval/Flags, "Deferring overlay ECL submit to Steam ECL hook #N", "ECL hook detected Steam with deferred overlay pending" vs "no deferred overlay pending", "Submitting Steam-deferred overlay ECL to queue %p (cmdList=%p, allocIdx=%d)", "Deferred overlay submitted #N (queue=%p, fence=%llu)", fallback submit log, "Post-Steam fence wait took X us (wasPending=%d)", fence-already-complete with mode info.
- **Source anchors**: `hook/d3d12/dx12_hook_main.cpp` (~line 955-1080: state struct, exports, SubmitSteamDeferredOverlay, IsSteamOverlayModulePath, ProcessFrame skip logic, DetourExecuteCommandLists ECL hook detection), `hook/present/dxgi_shared.cpp` (~line 1970-2150: deferral flag set, skip fence wait, post-CallOriginalPresent fallback + fence wait + clear).
- **Verification**: Build 0.1.2963 compiles, all 696 unit tests pass.
- **Open questions / stale-risk**:
  - ECL hook fires ~1 in 50+ frames — fallback path submits after Present, too late for current frame
  - Even when ECL hook DOES fire, black screen may persist — root cause may differ from ECL backbuffer clearing
  - No D3D12 debug layer / GPU validation active — potential resource state mismatches between Steam's ECL and CE's overlay ECL go uncaught
  - Steam's ECL may leave backbuffer in non-PRESENT state, making CE's `PRESENT→RT` barrier incorrect
- **Pending**: Strange Brigade DX12 testing with build 0.1.2963.

## Build 0.1.2947 — Black screen: ALL Steam handler invoke approaches fail — bypass-only fallback (Strange Brigade DX12)

- **Problem**: Build 0.1.2943 (explicit Steam overlay invoke) still produces black game content. Log confirms `TryInvokeGuardedExternalSteamOverlayPresent` IS called and invokes Steam's handler (`hook=00007FFF8725058A`), but the frame is black.
- **Root cause (refined)**: Three different approaches to invoking Steam's overlay handler ALL produce black game content:
  1. E9 JMP path: calling `dxgi!Present` (with Steam's E9 JMP)
  2. Explicit invoke: calling `g_externalOverlayPresentHook` (Steam's handler directly)
  3. Vtable restore: temporarily setting vtable[8] = dxgi!Present, calling Present, re-hooking

  Even when Steam's overlay renders nothing and just calls "next" to present, the game content on the backbuffer is lost. The most likely cause: Steam's init Present call in `AttemptSteamDX12OverlayInit` alters the GPU buffer state on the real game swapchain, changing how CE's subsequent PRESENT→RT barrier behaves. Some GPU drivers may discard/clear backbuffer contents on PRESENT→RT transition when the buffer's internal state tracking was modified by Steam's init.
- **Current approach**: Bypass-only for non-SL Steam path. The bypass trampoline calls `dxgi!Present+5` directly, skipping both CE vtable hook and Steam E9 JMP. Game content + CE overlay visible, but NO Steam overlay.
- **Pending solutions (to explore)**:
  - **Chain inline hook**: Install inline hook on `dxgi!Present` WITH chain to Steam's E9 JMP, avoiding vtable modification entirely. Risk: CE and Steam fight over `dxgi!Present` entry bytes.
  - **PE-read COM method**: Read original `IDXGISwapChain::Present` COM method from `dxgi.dll` PE `.rdata` section, find the method that does kernel state management before calling `dxgi!Present`.
  - **Skip CE overlay when Steam is active**: Let Steam own the Present call, render CE overlay separately via a different GPU queue or post-present mechanism.
  - **Separate overlay device/queue**: Create a separate D3D12 device and command queue for CE overlay rendering that doesn't touch the game swapchain buffers; composite via shared textures.
- **Source anchors**: `hook/present/dxgi_shared.cpp:3499-3515`.
- **Verification**: All 696 unit tests pass. Build 0.1.2947.

## Build 0.1.2943 — Black screen fix (corrected): explicit Steam overlay invoke instead of E9 JMP — s_originalVtable8Present was a no-op (Strange Brigade DX12)

- **Problem**: Build 0.1.2942 (with the vtable[8] COM method fix) still produced black screen. Log confirmed `s_originalVtable8Present=00007FFF86A4D9F0 (same=1)` — the saved vtable[8] was identically `dxgi!Present` (the inner function). **There is no separate COM method.** The build 0.1.2941 fix was a complete no-op.
- **Corrected root cause**: For this DX12 game, vtable[8] IS `dxgi!Present` (the inner function) — there is no COM wrapper method. Both `s_originalVtable8Present` and `presentOriginal` (= `oPresent`) point to the same address. Calling `dxgi!Present` (with Steam's E9 JMP) from `CallOriginalPresent` enters Steam's overlay handler via the inline JMP hook. The internal path Steam takes when entered through its E9 JMP on the function body differs from the path taken when invoked as a standalone hook target (`g_externalOverlayPresentHook`). The E9 JMP entry path produces black game content — the exact GPU-level mechanism is complex but confirmed by repeated testing.
- **Fix**: Replace the `s_originalVtable8Present` / E9 JMP path with `TryInvokeGuardedExternalSteamOverlayPresent`. This calls Steam's overlay handler directly via `g_externalOverlayPresentHook` (the resolved E9 JMP target, saved during `InstallPresentInlineHooks` at line 2992-2996). Steam renders its overlay, calls "next" (original dxgi!Present body or re-entrant DetourPresent → bypass), and presents normally. CE's overlay submission + fence wait happens in `DetourPresent` before `CallOriginalPresent`.
- **Historical wrapper observation, not a nonblocking guarantee**: `CWrapDXGISwapChain::Present` sets `g_InWrapperPresent = false` before delegating to the detour hook. That only clears the wrapper-policy rejection; source-thread provenance is still mandatory whenever a runtime can Present from workers.
- **Fallback**: bypass trampoline (game content + CE overlay visible, Steam overlay dropped for that frame).
- **Source anchors**: `hook/present/dxgi_shared.cpp:3475-3516` (non-SL explicit Steam invoke), `dxgi_swapchain_wrap.cpp:916-920` (g_InWrapperPresent = false during delegation).
- **Verification**: All 696 unit tests pass. Build 0.1.2943.
