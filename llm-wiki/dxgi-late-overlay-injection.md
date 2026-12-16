# Late DXGI Overlay Injection

Last cross-checked: 2026-12-14 (Streamline-hosted compute-only FFX interpolation under OptiScaler + DLSS Enabler 2x/4x FG, MFG tearing cadence rate estimation, high-refresh 240 Hz+ graph scroll lead cap, and `sl.dlss_g.dll + 0x3f429` external crash attribution; 2026-12-13: FG proxy swapchain vtable/SetColorSpace1/inline refusal, vtable-scoped Present retry, non-cyclic nested vtable Present forwarding, and OptiScaler-hosted Streamline module classification; 2026-10-12: native x64 entry reservation and isolated late-entry regression; full closing gate passed on 0.1.7132; initial HOTS/DXUP/RTSS user retest reports the issue resolved; latency feed already unavailable before this fix).

Primary sources:
- `hook/present/dxgi_shared_hooks_present.cpp`
- `hook/present/dxgi_present_hook_policy.h`
- `hook/present/dxgi_shared_hooks.cpp`
- `hook/present/dxgi_shared_hooks_present_vtable.cpp`
- `hook/present/present_vtable_dispatch.h`
- `hook/present/dxgi_shared_overlay_admission.cpp`
- `hook/runtime/main_overlay_detect.cpp`
- `hook/hooking/inline_hook_deep.cpp`
- `tests/test_overlay_present_admission.cpp`
- `tests/flow/test_flow_overlay_follower.cpp`
- `tests/flow/test_flow_overlay_entry.cpp`
- `tests/flow/fakes/streamline/late_present_entry.h`

Scope: the order where CE already intercepted game output before a foreign overlay loads.
For the wider hook-chain, shutdown, FG and interposer contracts, see
[third-party coexistence](dx12-overlay-third-party-coexistence.md).

## Late foreign followers and swapchain admission (2026-10-12)

- Session `20261012_185851`, 0.1.7124, DXUP: native output was established before RTSS
  loaded. After the second RTSS load, the same output repeatedly took `Bypassing DX12
  ProcessFrame` because RTSS was the immediate caller; the coverage ledger reported an
  unaccounted Present. A later follower can call a CE entry hook installed before it,
  so the old top-versus-deep assumption does not establish helper ownership.
- `hook/present/dxgi_shared_overlay_admission.cpp` centralizes both Present methods. Creation-tracked
  helper identity is authoritative; a foreign caller is diagnostic only. Ordinary helpers
  remain excluded even when a native/deep forwarding frame hides their overlay caller.
  EOS/Social Club creation tags retain the existing stack-proven startup handoff.
- Marker `Overlay chain ownership` reports helper/tag/startup evidence and the decision
  through `ChangeGate`. `test_overlay_present_admission.cpp` pins policy and production wiring;
  `FlowOverlayFollower` exercises late foreign forwarding of native/translated Present and
  Present1, exactly one overlay/gamma/capture publication per frame, and helper exclusions.
  Restoring old admission processed only 8/16 output frames and wrongly processed helpers.
- Installed DXUP plus real RTSS/game validation of the admission fix happened in session
  `20261012_205937` (below): the output stayed covered as designed. The same session is
  also the evidence for the remaining late-join problem.

### Inject-after-CE order: reserve native entries before the late join (2026-10-12)

- Session `20261012_205937` (0.1.7128, HOTS + DXUP, user-reported): RTSS injected ~60 s
  after CE. The corrected admission kept the output covered (`action=process-output`,
  ledger clean), but the game stuttered (2-4 stretched frames of 17-32 ms every
  ~190-200 ms, 115 fps average) and the RTSS OSD blinked per frame. CE's own per-frame
  work is unchanged (`[PRESENT STAGE COST] own` ~0.4 ms) - the stretched frames are
  outside CE's detour. The same game + DXUP with RTSS loaded BEFORE CE's install
  (`20261012_171627`, `_171826`, `_193819` run 2, below-chain mode) is smooth (run 2:
  138 fps, p95 7.4 ms) with a stable OSD (user-confirmed).
- Working theory (unproven): the five-byte entry dance. A late-joining RTSS saves CE's
  prepend bytes as its "original" (pristine bytes when it hooks first), and its
  restore/call/re-patch cycle can leave CE's state at the entry between calls, bypassing
  its own handler on some frames (per-frame OSD blink) and driving re-hook churn (the
  ~200 ms stalls). The `foreign re-hook took the Present entry from CE` watch cannot see
  this: it samples inside CE's detour, i.e. inside RTSS's restore window, where the entry
  always reads as CE's.
- Diagnostics added for the retest: the late-join warning now names the state for ANY
  tracked overlay meeting CE's prepend (`>= 1`; it was gated on `>= 2` and silently
  missed the single-RTSS inject-after-CE case); `Present entry chain state: sample N/M`
  logs the live entry bytes, `ceOwnsEntry`, the resolved jump-target owner and the
  present view five times over ~4 s from the hook thread (armed by the overlay load);
  `DetourPresent: Present chain participant changed #N: caller=... foreignOverlay=0/1`
  reports caller-class transitions per Present (first 8, then every 1024th) - per-frame
  alternation names the bypass. `[HookThreadStages] ... wakes(event/timeout/notify)`
  attributes hook-scan churn (notification-driven at 50-90 passes/s after RTSS loads).
- New evidence: `20261012_224006`, 0.1.7129, RTSS loaded at 22:41:11.953. All five
  off-Present samples still see CE's FF 25 entry (`ceOwnsEntry=1`); the immediate caller
  alternates RTSS/DXUP after the join. CE's own frame work stays around 0.3 ms;
  steady presentation reports 138.4 fps before the load and 115.8 fps afterwards.
  CSV windows (frames 1100-1900 vs 3600-5100) measure 138.4 vs 113.7 fps,
  p95 intervals 7.406 vs 24.990 ms, p99 7.639 vs 31.737 ms; intervals over 16 ms
  rise from 0/801 to 190/1501. CE's measured frame work stays 196.1 vs 200.6 us.
  This supports the shared-entry explanation; the exact cause of RTSS's periodic stalls
  has not been measured inside RTSS. `owner=<no jump>` was a diagnostic limitation:
  the ownership primitive returns no target for an intact CE patch or a never-owned entry.
  The probe now decodes E9/FF 25 directly when that output is null.
- Fix: `SelectPresentInlineHookRoute` selects the existing body-hook installation
  at bootstrap for native system-DXGI Present/Present1 (x86 too since 2026-10-17), even with
  zero loaded overlays. Reserve at least 14 entry bytes (x86: 6) so every recognized foreign
  patch remains outside CE's body patch. CE therefore never enters the later overlay's saved
  entry chain on this route;
  a notification-time handback is unnecessary and could already be too late.
- Native membership is checked for both exposed methods. Foreign implementations
  and an existing entry-view partial install retain their established paths. A refused
  body hook keeps the existing zero/one-overlay entry fallback; two overlays still forbid
  that prepend. Missing method coverage remains unlatched for a later swapchain event.
- A reserved native entry must not suppress an independent frontend/vtable view. The
  closing gate exposed three existing failures when the old leave-entry flag was applied
  globally: translated ownership discovery and foreign Present/Present1 predecessors.
  `PresentVTableMethodsTargetSystemDXGI` now checks both exposed methods, unwrapping
  CE's known vtable adapters to their exact predecessors. Without a loaded foreign overlay,
  non-native methods keep their existing vtable interception; native slots stay pristine.
  With an overlay already loaded, the established foreign-chain exclusion stays in force.
  The existing resize-before-Present source guard now anchors the actual ownership branch,
  rather than its diagnostic wording, preserving the same ordering assertion.
- `FlowOverlayEntry.LateEntryRestoreCyclesPreserveBothPresentMethodsAndOutputWork` fails
  on old production code (`state=3`, both entry prepends; expected `12`, both body views).
  With the fix, an independent fake DLL loaded as RTSS installs FF 25 entry patches after
  CE has rendered, then restores/calls/re-patches on every Present and Present1. Two
  install/removal cycles cover 16 native/translated frames, exactly one foreign invocation,
  CE overlay/gamma/capture publication per frame, restored entry bytes and no D3D12 errors.
  Sixteen frames keep the isolated unconsumed capture ring within its capacity.
- Commit `4edc1271`; targeted native policy/source and all 17 focused frontend/follower/
  entry/interposer scenarios pass. Closing gate `20261012_230801_build_7132` passed in
  333.4 s: unfiltered native suite, 41 Python groups, all 64 WARP FG flows, PE/import/PDB
  privacy checks and fresh installer `captureengine-setup-0.1.7132.exe` (39,779,286 bytes).
  The opt-in external IPC discovery probe remains skipped without its configured host.
  Optional lint/sanitizer/fuzz/runtime matrix gates were not run for this change.
- Installed retest `20261012_231419`, 0.1.7132: the user reports the stutter/flicker appears
  fixed. All five entry samples show `ceOwnsEntry=0`, `presentView=below-chain`; the first
  two resolve RTSS's E9 and the later samples see its restored pristine bytes. The
  23:15:29 pacing health sample after RTSS loaded reports 138.3 fps, 132.5 fps 1% low.
  Present1's bootstrap body patch was refused; its coverage remains explicitly partial
  for the next swapchain event, while this game's Present uses the successful body view.
- The same retest's PC latency stays unavailable because its service-owned ETW consumer
  receives no runtime/flip/blank/input events. Session `20261012_224006` already had the
  same all-zero feed, and the user confirms latency was broken before this change.
  The independent ETW session fix restores latency in installed HOTS/DXUP session
  `20261013_000827` on 0.1.7133; see [display-change timing](display-change-timing.md).

## Frame-generation proxy swapchains, vtable-scoped retry, and OptiScaler-hosted Streamline (2026-12-13)

- **Symptom (Alan Wake 2 DX12 + OptiScaler `FG Input=DLSSG via Streamline`, `FG Output=DLSSG` / `FFX + Enabler` 3x MFG + RTSS, RX 9070 XT, build 0.1.7697):** OptiScaler showed `Status: OFF` in the graphics menu, and leaving the menu collapsed gameplay to 0.03-0.12 FPS frozen frames requiring Ctrl+Alt+Del (zero flips reaching DWM, `[SCANOUT STALL]`, `sl.dlss_g.dll` waiting 30 ms/Present in `KERNELBASE.dll`).
- **Three interacting root causes:**
  1. `DX12Hook::Init()` correctly rejected its temp swapchain (`sl.interposer.dll`), but `DX11Hook::Init()` ran next: its WARP `D3D11CreateDeviceAndSwapChain` went through OptiScaler's `dxgi.dll` -> `sl.interposer.dll` and returned a `sl::DXGISwapChain` proxy. `DXGIShared::InstallHooks(sc, true)` claimed `sl.interposer.dll`'s vtable (`dxgi_shared_s_hookedVTable`) and inline-hooked `sl.interposer.dll!SetColorSpace1`. When the real D3D12 system-DXGI swapchain arrived, `ShouldRetryPresentInlineHookInstall()` saw `swapchainVTableClaimed == true` (for the unrelated Streamline vtable) and skipped `InstallPresentInlineHooks`, while `InstallSwapchainPresentVTableHooks` refused the distinct vtable (`old != new`). With no deep-body hooks, `TakeStreamlineRuntimeSwapchainView` wrapped the real swapchain in `CWrapDXGISwapChain` (blocking `IID_IStreamlineBaseInterface` and OptiScaler/ReShade QI IIDs), and both outer and inner `sl.interposer.dll` proxies hit CE's vtable hook every frame (~39.9k swapchain ping-pong reinits in the menu).
  2. When the user left the menu and `slDLSSGSetOptions(ON, generated=2)` set `g_StreamlineFGRunning=true`, `outer->Present()` entered `DetourVTablePresent` (`s_presentRecurseDepth=1`) and called `inner->Present()` on the same thread; `DetourPresent`'s early `isReentrant` guard had `oPresentTrampoline == nullptr && oPresentBypass == nullptr` and returned **`S_OK` without presenting**, stalling the pipeline until CE's front-signal detector timed out 240 frames later, flipped `SL FG` OFF for 1 frame, and repeated.
  3. `IsFrameGenerationRuntimeModulePath` (`hook/overlay/overlay_compat_detail/module_table.h`) excluded XeFG and FFX modules from the `"optiscaler"` overlay folder token, but omitted `IsStreamlineFrameGenerationModulePath(baseName)`, so `OptiScaler\streamline\sl.dlss_g.dll` and `sl.interposer.dll` were classified as `foreignOverlay=1` (`FrameKind::kThirdPartyOverlay`) and skipped by below-chain originator walks.
- **Fixes (`e24a7f75`, `33ead822`, `4c3e98ef`):**
  - `IsFrameGenerationRuntimeModulePath` now includes `IsStreamlineFrameGenerationModulePath(baseName)` (`PresentOriginatorPolicyTest.OptiScalerHostedStreamlinePresentOriginatesInStreamlineBelowForeignChain`).
  - `IsFrameGenerationProxySwapchainMethodPath` (`dxgi_present_hook_policy.h`) rejects Streamline/FFX/XeFG/NvPresent proxy swapchain methods in `InstallSwapchainPresentVTableHooks`, `InstallSetColorSpace1InlineHook`, and `InstallPresentInlineHooks`; `ScopePresentMethodViewsToVTable` scopes `ShouldRetryPresentInlineHookInstall(pSwapChain)` to `pSwapChain`'s own vtable (`DXGISharedTest.PresentCoverageAndRetryAreDecidedPerMethod`, `FrameGenerationProxySwapchainMethodPolicyRejectsRuntimeProxiesOnly`).
  - `ScopedVTableCall::IsReceiverActiveInEnclosingCall` + `TryForwardReentrantPresent[1]VTableCall` (`present_vtable_call.h`, `dxgi_shared_hooks_present_vtable.cpp`) forward non-cyclic distinct nested swapchains (`outer -> inner`) in `DetourPresent` (early guard + `ExecuteStartupRouting`) and `HandleReentrantPresent1` instead of dropping them with `S_OK`, while still breaking same-swapchain (`A -> A`) and mutual (`A -> B -> A`) cycles with rate-limited logging (`PresentVTableFixture.ReentrantVTableForwarding*`).
- **Follow-up retest on build 0.1.7704 (same setup):** the 0.x FPS freeze and swapchain ping-pong were eliminated (real DXGI deep-body hooks installed cleanly, PostSL rendered 100%, 38,452 frames, native 101.2 FPS), **but OptiScaler's `FG Output: DLSSG` (`FFX + Enabler`) remained `Status: OFF` (`FG Off`)** even though `DLSSG Settings` updated to `Default (3X)`.
- **Round 2 root cause & related hazards established from the 0.1.7704 session:**
  1. **Co-resident Streamline core-slot self-heal wiped `slSetTagForFrame` (`hook/streamline/streamline_hook_install.cpp`):** Alan Wake 2 loads its own Streamline 2.7.0 (`sl.interposer.dll` + `sl.common.dll`), and OptiScaler loads a second co-resident Streamline 2.14.16-rc2 stack under `OptiScaler\streamline\`. CE inline-hooked `OptiScaler\streamline\sl.interposer.dll!slSetTagForFrame` (not exported by 2.7.0). Immediately afterward and on every scan, `InstallHooksForModule` saw `OptiScaler\streamline\sl.common.dll`, treated `installedModuleMask` as stale because no core target lay inside that second `sl.common.dll`, and cleared every core slot outside `module`, `GetModuleHandleA("sl.interposer.dll")` (game's 2.7.0), and `GetModuleHandleA("sl.common.dll")` (game's 2.7.0) — **wiping `streamline_hook_g_Original_slSetTagForFrame` to `null` while its entry JMP stayed active**, so every OptiScaler `slSetTagForFrame` call returned `eErrorInvalidState` (38) and starved `FG Output: DLSSG` of all frame inputs.
  2. **FFX dual-backend clobbering (`hook/ffx/ffx_hook_api.cpp`, `hook/ffx/ffx_api_parsing.h`):** both `amd_fidelityfx_framegeneration_dx12.dll` and `amd_fidelityfx_framegeneration_vk.dll` were loaded; `FFXHook::Init()` continued past the DX12 DLL into the VK DLL, overwriting CE's global `ffx_hook_g_Original_*` pointers with the Vulkan DLL, arming a DX12 VEH breakpoint on `amd_fidelityfx_framegeneration_vk.dll`, and repeating ~85 ms module sweeps every second.
  3. **Internal DX11/DX12 temp probes entered OptiScaler's `dxgi.dll` + `sl.interposer.dll` (`hook/wrappers/wrapper_hooks.cpp`, `hook/d3d12/dx12_hook_hook_install.cpp`):** `Wrapped_CreateDXGIFactory/1/2` ignored `DX12_IsInternalDXGISwapchainProbe()` and routed `d3d11.dll`'s WARP probe through OptiScaler's `dxgi.dll` -> `sl.interposer.dll!CreateSwapChain`, and `HookSwapchainVTableViaTempSwapchain` used `GetModuleHandleA("dxgi.dll")` before `GetSystemDXGIModuleHandle()`.
  4. **RTSS ECL log ping-pong (`hook/d3d12/dx12_hook_ecl.cpp`):** `s_overlayCallerGate` keyed only by `pThis` while putting `callerFromThirdPartyOverlay`/`forwardsApplicationLists` in the value key, causing alternating game-forwarding and OSD submissions on the same queue to emit ~57k lines per session.
- **Round 2 fixes (`6d43381f`, `0ff1432f`, `890e27cf`):**
  - `hook/streamline/streamline_core_reload_policy.h` + `streamline_hook_originals.cpp` (`StreamlineCoreReloadPolicyTest.*`): never clear a core hook slot whose recorded target still resides in any loaded Streamline core module; inspect newly arrived co-resident core instances once without clearing `IATPatchesMask` or live slots (with lock-free eviction in `OnModuleUnloaded`), and forward `slDLSSGSetOptions`/`slReflexSetOptions` unmodified when no override is applied.
  - `hook/ffx/ffx_api_parsing.h` + `ffx_hook_api.cpp` (`FFXApiParsingTest.DualBackendFFXModulesSkipMismatchedGraphicsApi`): exclude `_vk.` FFX modules from DX12 VEH breakpoints and skip mismatched-API FFX modules once a matching backend is hooked.
  - `hook/d3d12/dx12_overlay_policy/overlay_submission.h` + `hook/wrappers/wrapper_hooks.cpp` + `hook/d3d12/dx12_hook_hook_install.cpp` (`Dx12FactorySlotPolicyTest.InternalSwapchainProbesBypassThirdPartyDxgiProxyForSystemDxgi`): route internal swapchain discovery probes directly to system `dxgi.dll`; include submission classification in `s_overlayCallerGate`'s stream key.
- **Round 3 retest & fixes (2026-12-14, build 0.1.7166, session `dargo4`, Alan Wake 2 + OptiScaler + DLSS Enabler 2x/3x/4x MFG):**
  - **2x/4x overlay disappeared ingame and returned in menus (`266445bd`, `b48b5d2f`):** in 2x (`generated=1`) and 4x (`generated=3`) modes, `sl.dlss_g.dll` stayed the sole DXGI presenter (`[PRESENT ORIGIN]` 100% `streamline`), while `nv.sl.dlss_g.thread.dlssg` drove `amd_fidelityfx_framegeneration_dx12.dll` purely as a compute-only interpolator (`effectId=0x20000`, no `0x30000` FFX swapchain context, `ffxConfigure` with `swapChain=null` and `presentCallback=null`). CE treated that configure as native FSR FG replacing DLSS-G, ran `FG transition DLSS_FG -> FSR_FG`, suspended PostSL (`postsl-inactive`) and forced `syncInit=false` (`overlay-backend-uninitialized`); 5 ms later `slDLSSGSetOptions(ON)` restored `DLSS_FG` without re-arming PostSL, leaving the overlay blank for up to 4,113 frames / 16.9 s until pausing into menus (`SL OFF`). Fixed via `ShouldTreatFFXConfigureAsStreamlineHostedAuxiliaryCompute` / `ShouldBypassNativeFSRTeardownForDestroyedContext` (`hook/ffx/ffx_api_parsing.h`, `ffx_hook_context.cpp`, `ffx_hook_context_destroy.cpp`, `ffx_hook_internal.h`, `FFXApiParsingTest.StreamlineHostedComputeOnlyFFXDoesNotHijackActiveDLSSG`) and mirrored in WARP DX12 flow tests (`FlowDLSSGApiTool.StreamlineHostedComputeOnlyFFXPreservesOverlayAcross2x3x4xModes`, `FlowDLSSGApiTool.StreamlineHostedToolCopyComputeOnlyFFXAndSwitchToNativeFSR`).
  - **Tearing 3x/4x MFG `outputFps` inflation & high-refresh graph scroll stutter (`efd45f50`):** after VSync turned off (`sync=0 flags=0x200`, `hsyncDpcMpo`), 3x MFG on AMD RX 9070 XT scanned out `{2.0 ms, 2.0 ms, 9.3 ms}` bursts (real ~226 FPS mean, `p50=2.0 ms`). `CadenceIntervalRing` (`hook/metrics/system_latency_windows.h`) anchored hitch rejection at `4 * median` (8.0 ms), discarding every 9.3 ms slot and publishing 491–549 FPS (`SystemLatencyCadenceTest.*`); now anchored at `max(4 * median, 2 * p80)` for `n >= 10`. At 225–240 Hz under ~36 ms ETW reorder+flush latency (`~9` slots), `GraphScrollCursor::Advance(GraphCadenceSnapshot)` (`hook/overlay/graph_scroll_policy.h`) capped `boundedLead` at `kMaxDryStreak=8` while adding unbounded `lead` to `target`, pinning `position_` to `newest` (`samePosition` ~50%, `jumps` ~20%); raised cadence lead cap to `kMaxCadenceLeadSlots=16` and used `boundedLead` in `target` (`GraphScrollCursorTest.HighRefreshMultiFrameGenWithTelemetryLatencyScrollsWithoutCeilingHoldsOrJumps`). Also metered `Streamline Hook: Resolved feature hooks after loaded-module scan` via `ChangeGate` (`streamline_hook_install.cpp`) so absent optional `slReflexSetConstants` no longer emits ~900 duplicate lines/session.
  - **PID 14320 crash dump (`crash_external_fatal_exit_NtTerminateProcess_c0000005_bbde10db.dmp`):** `0xC0000005` null-pointer read (`[rax+0x20]`, `rax = [rbx+0x88] = 0`) at `OptiScaler\streamline\sl.dlss_g.dll + 0x3f429` (`dlfg.cpp`) on thread `nv.sl.dlss_g.thread.dlssg` (`0x1c18`) with `dxgi.dll` (OptiScaler) above it; no CE frames in the faulting stack (CE appeared only in `HookedNtTerminateProcess` after `RtlUserThreadStart+0x55` caught the unhandled AV).
  - **Same crash again in `dargo5` (2026-12-16, build 0.1.7168): trigger is the focus return, not CE's FPS limiter.** Identical `sl.dlss_g+0x3f429` null read on `nv.sl.dlss_g.thread.dlssg`, no CE frame in the faulting stack. The report blamed enabling the limiter while alt-tabbed, but `dargo4` crashed with the limiter INACTIVE for the whole session. Shared sequence: focus returns -> the caller issues `slDLSSGSetOptions` OFF then ON 5-10 ms apart -> the Enabler re-creates its FFX context (`0x20000`) ~1.2 s later -> fault. Focus returns in these two sessions: 2x/4x (compute-only FFX) crashed 2 of 2, 3x (no FFX re-creation) survived 2 of 2.
    - CE's side in `dargo5`: limiter `basic`, 2 waits over 50 us in 597 frames (background base rate 26 fps against a 55 fps target), no Reflex/NvAPI limit sent (`ceCapActive=0 override=0 frameLimitUs=0`, so nothing reached an Anti-Lag 2 translation), tags forwarded unchanged (`Recorded inject overlay into` = 0).
    - **Reading trap:** the ~6 s between `Frame Generation context CREATED` and the termination is not a hang before the fault. Every thread, CE's 1 Hz hook thread included, is silent for it, which fits a crash reporter suspending the process; the fault itself is probably right after the context creation.
    - Next report: `fg_transition_trace_<pid>.txt` now carries the fault's time, its call chain and the last Streamline tag calls (`debug-tools.md`), so a missing buffer role around the OFF/ON pair is visible.
    - Unproven: whether it also happens without CE. A run with CE closed (2x or 4x, alt-tab out for ~30 s and back) decides it.
  - **Spiky display frame times with MFG on Radeon (`dargo4`/`dargo5`, 2026-12-16): the flips are uneven, CE does not mismeasure them.** Not an AMD FSR swapchain either: FFX is compute-only here (above), every Present comes from `sl.dlss_g` (`[PRESENT ORIGIN]` streamline=all, ffx=0).
    - V-Sync decides it (240 Hz panel). `jag` = mean change between neighbouring intervals, display / present:

      | run | V-Sync | output fps | display jag | present jag | display p50 / p99 |
      | --- | --- | --- | --- | --- | --- |
      | `dargo4` 3x | on | 232 | 335 us | 150 us | 4.1 / 5.2 ms |
      | `dargo4` 3x | off | 229 | 4872 us | 161 us | 2.0 / 9.5 ms |
      | `dargo5` 4x | on | 240 | 97 us | 656 us | 4.1 / 4.2 ms |
      | `dargo5` 4x | off | 292 | 4835 us | 189 us | 1.8 / 10.8 ms |

    - The `dargo4` pair has the same rate below the refresh limit, so exceeding the VRR range is not required (it may add to `dargo5`). Its tearing flips complete through `hsyncDpcMpo`, the kernel's latch interrupt, not the programming time.
    - Inferred mechanism: presents leave the CPU evenly (4.36 ms at 3x), but a flip waits for its GPU work. Present-to-display 5.8 / 3.3 / 0.9 ms over a group turns even presents into 2.0 / 2.0 / 9.2 ms, which matches the measured series and p95/p50/min (5.8 / 3.2 / 0.7 ms). Mixed-window `gpuQueue` p95 is 5243 us. V-Sync's queue hides the difference.
    - GeForce DLSS 4 is the mirror image (bunched presents, even display) because the driver meters the flips; CE applies that schedule from `nvFlipSchedule`. Here `received=0`, and no AMD equivalent was seen. A driver holding flips after the kernel's completion event would be invisible to CE and PresentMon alike; not excluded, no evidence for it.
    - Do not smooth the graph. Open: a CE-closed PresentMon run (V-Sync off) to exclude CE's overlay as a contributor.
    - Diagnostic gap: `immediateMpoFlip` completions drop the association before `QueuePacket_Stop`, so `milestones(ready=)` stays empty for exactly these flips in `dargo5`.
  - **DX11 WARP temp swapchain probe still entered `sl.interposer.dll` during startup:** even after Round 2 routed `CreateDXGIFactory` to system `dxgi.dll`, `sl.interposer.dll` hooks `IDXGIFactory::CreateSwapChain` on the system factory's vtable, so `DX11Hook::Init()`'s WARP `D3D11CreateDeviceAndSwapChain` still created and destroyed a throwaway `sl.interposer.dll` proxy swapchain ~500 ms before AW2 created its real DX12 swapchain (immediately rejected by `DXGIShared::InstallHooks` anyway, and a prime suspect for OptiScaler starting with MFG=Off until re-enabled in OptiScaler's menu — confirmed in all 3 `dargo4` launches where gameplay started at ~105–110 FPS with `generationObserved=0` despite unmodified `slDLSSGSetOptions(on, generated=2)`). Guarded with `ce::vulkan_renderer_policy::ShouldRunD3D11TempSwapchainProbe` (`hook/present/vulkan_renderer_policy.h`, `hook/d3d11/dx11_hook.cpp`, `D3D11HookInstallPolicyTest.*`): skips the synthetic WARP temp swapchain whenever an FG runtime/interposer is loaded or a non-system `dxgi.dll` proxy is present in a D3D12-capable process before any app D3D11/10 device exists, leaving passive D3D11/10 IAT/export hooks active.
- **Pending:** user hardware retest on Alan Wake 2 + OptiScaler + DLSS Enabler (2x/3x/4x MFG, RX 9070 XT) — plus `OptiScaler.log` if MFG still starts OFF after the DX11 temp-swapchain fix.
