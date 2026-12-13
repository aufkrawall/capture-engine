# DX12 Injection Bootstrap

ECL caller ownership, last verified 2026-12-01: `dx12_hook_ecl.cpp` samples the current queue's live slot only for an
overlay caller. `dx12_overlay_policy/ecl_caller_gate.h` excludes that caller's lists only with CE at that entry;
a follower entry or missing proof stays counted as game/unproven. CE is "at the entry" in two forms: its detour in the
slot (vtable hook) or D3D12Core's native method in the slot with CE's inline patch still intact
(`dx12_queue_dispatch::InlineEclEntryOwnedByDetour`, which re-reads the entry bytes). Since the inline queue hook
(922667a0, 2026-11-21) the slot always keeps the native method, so the detour-only comparison classified every overlay
submission as unproven and silently disabled D3D12 third-party capture exclusion (Strange Brigade DX12 + RTSS +
Steam recorded RTSS's OSD, session 20261201_212237: RTSS's `ExecuteCommandLists` enters CE's inline detour, CE's
trampoline then enters RTSS's own earlier body hook - stack `capture_hook!DetourExecuteCommandLists` ->
`RTSSHooks64+0x71a86` -> `D3D12Core`). `FlowQueueDispatch.AnOverlaysOwnSubmissionThroughAnInlineHookedQueueIsNotTheGamesWork`
pins it with a real inline hook and an RTSS-named stand-in. Overlays drawing through D3D11On12 (RTSS's D3D12 OSD)
never call ECL or CreateCommandList themselves: a list created by a system dispatch module is attributed to the first
module above the dispatch frames only when a translation layer (system `d3d11on12.dll`/`d3d9on12.dll`) is among them
(`DXGIShared::ResolveOverlayBehindGraphicsDispatch` -> `present_originator::ClassifyDispatchedCreation`, creation path
only), and `ID3D12Device4::CreateCommandList1` is classified like `CreateCommandList`
(`FlowQueueDispatch.ListsAnOverlayCreatesThroughD3D11On12AreTheOverlays`). Invariant: DXGI's and the D3D12 runtime's
own lists are never an overlay's, whoever is up the stack - DXGI creates a swap chain's present list inside Steam's and
RTSS's CreateSwapChain hooks and submits it inside every Present, after ProcessFrame reset the frame state; taken for
Steam's (0.1.7569-0.1.7572), that submission cadence-skipped and marked the *next* frame captured on every Present, so
recordings froze (`Pacing capture skip` once per frame, `Publish frame=` ~never; `FlowThirdPartyCapture.*` creates the
game's swap chain through the stand-in and checks every frame is recorded without the OSD). The log names such a list:
`leaves command list ... to the system: <dxgi/D3D12 module> created it inside <overlay>'s hook`. CE's
`IsRecursivePresent` scope does not cover `ExecutePresentCore` (released at the end of `ExecuteStartupRouting`), so it
cannot tell "inside CE's Present" for the real Present call. There is no process-wide direct-caller history:
an already-loaded overlay can install later without a module-load notification, and other queues prove nothing.
`EclCallerGateTest` covers late install/removal, independent queues and missing proof. The per-queue change-gated
`ExecuteCommandLists from ...: overlay-owned|game or unproven` line includes the sampled live entry. Hardware retest
with a real overlay installing late remains useful; native FG flow scenarios check the surrounding routes.

Last cross-checked: 2026-11-06 (late native-DXGI retry admission; Mirror's Edge x86/DXUP/Steam live startup on 0.1.7433); 2026-10-28 (a create supersedes the hidden-window record parked at its address; promotion
compares the output window); 2026-10-25 (held and exiting peers in quiescence, first-D3D12-evidence log; resident-hook reconnect: direct log rebind and parked-worker resume); 2026-10-16 (native image notification ownership and loader-return coalescing;
2026-10-15: process-only service trace lease and PID-first Vulkan parent proof; 2026-10-14:
provider readiness and ETW handoff; live game/service retest pending).

Primary sources:
- `captureengine/injection/injection.cpp`
- `common/graphics/vulkan_layer_host_directory.h`, `hook/vulkan_layer/layer_renderer_bootstrap.cpp`
- `captureengine/injection/injection_manager.cpp`
- `captureengine/injection/injection_wmi_events.cpp`
- `captureengine/injection/injection_inject.cpp`
- `captureengine/injection/injection_policy.h`
- `captureengine/injection/inject_main.cpp`
- `captureengine/injection/inject_config_publication.cpp`
- `captureengine/injection/inject_lifecycle.cpp`
- `captureengine/media/media_main.cpp`
- `runtime/desktop/pseudo_overlay.cpp`
- `common/overlay/inject_overlay_policy.cpp`
- `common/ipc/shared_defs.h`
- `hook/runtime/main.cpp`
- `hook/runtime/main_hookthread.cpp`
- `hook/runtime/main_injection.cpp`, `tests/test_early_loader_bootstrap.cpp`, `tests/flow/test_flow_loader_bootstrap.cpp`
- `hook/runtime/main_install.cpp`
- `hook/runtime/main_host_lifecycle.cpp`
- `hook/runtime/ipc_client.cpp`
- `hook/vulkan_layer/layer_ipc.cpp`
- `hook/d3d12/dx12_sampler_hooks.cpp`
- `hook/d3d12/dx12_device_creation_report.cpp`
- `hook/d3d12/dx12_hook_hook_install.cpp`
- `hook/streamline/streamline_inline_hook_batch.{h,cpp}`
- `hook/d3d12/d3d12_device_creation_policy.h`
- `hook/wrappers/wrapper_hooks.cpp`
- `hook/hooking/iat_hook.cpp`
- `hook/hooking/iat_import_table.h`
- `hook/hooking/inline_hook.cpp`
- `hook/hooking/inline_hook_deep.cpp`
- `hook/hooking/inline_hook_pristine_image.h`
- `hook/hooking/inline_hook_batch.cpp`
- `tests/test_d3d12_device_creation_policy.cpp`
- `tests/test_crash_handler.cpp`
- `tests/test_shared_runtime_state.cpp`
- `tests/test_capture_coordinator_source.cpp`
- `tests/test_inject_capture_source.cpp`
- `tests/test_inject_capture_source_part2.cpp`
- `tests/test_process_ipc.cpp`

## Scope
This page describes how DX12 injection and overlay bootstrap currently work, with emphasis on how to make inject and overlay behavior work optimally for DX12 games without turning the wiki into a substitute for the code.

## Facts
- Static interposer replacement is a creator-side pre-import transaction, distinct from the loader hooks
  below. Shell/storefront/launcher creation-only clients and newly-created launcher readiness handoffs are
  described in `startup-runtime-overrides.md`. Ordinary game attachment still covers late/runtime loads;
  a same-generation static import is substituted before any game import is initialized.
- Host-side injection currently uses a delayed-injection thread instead of injecting blindly at process start.
- The startup scan also discovers already-running whitelisted processes. It queues them through the same graphics-probe injection path, so starting CaptureEngine after a DirectX/OpenGL title is supported without changing the established game-start path.
- **Process monitoring begins only after the pre-injection target callback exists.** The
  `InjectionManager` constructor resolves its two DLL paths but does not subscribe or scan.
  `inject_main` installs the callback that publishes the exact profile target and resolved config,
  then calls `StartMonitoring`; a discovery callback can therefore never race ahead of target
  publication. The direct suspended-launch helper intentionally constructs a manager without
  monitoring because it invokes `InjectEarly` for one already-known PID.
- **Process-start tracing uses real-time ETW via the elevation service, with native polling fallback.**
  Process discovery first checks if `ce::elevation::ServiceEnabled()`, leasing the elevation service's
  real-time ETW trace session (`CE_DisplayTiming_Elevation`) which enables `Microsoft-Windows-Kernel-Process`
  (Event ID 1, `ProcessStart`) with 1 ms buffer flushing (`EVENT_TRACE_USE_MS_FLUSH_TIMER`). `EtwMonitor`
  consumes events in-process in <1 ms, extracting PID and image name and invoking `HandleEtwProcessStart`
  under the `ETWStartTrace` tag. If elevation is unavailable, it falls back to `Win32_ProcessStartTrace`
  (if elevated) or `ce::process_start::Poller` (`ProcessPoll`), a 250 ms `NtQuerySystemInformation` sweep.
  - **The process lease enables the process provider only (2026-10-15).** Until then discovery leased the
    service's display trace (`AcquireTrace`), so for the whole CaptureEngine lifetime the DXGI present, DxgKrnl
    packet/flip/vsync, Intel/NVIDIA frame and Win32k input-retrieval providers fired in every process on the
    machine, game or not. `AcquireProcessTrace`/`ReleaseProcessTrace` (operations 7/8, advertised by
    `kProcessOnlyTraceCapability`) lease the same session for `ProviderGroup::ProcessStart`; the first display
    lease adds `ProviderGroup::Display` and the last one disables it again (`TraceLeaseCounter` in
    `common/ipc/elevation_trace_lease.h`, `elevationservice/service_trace.cpp`). One session, so no extra ETW
    budget. An older service drops a connection that sends it an unknown operation, so the client sends the new
    one only when Hello advertised the bit and otherwise keeps the old shared display lease
    (`[Inject] Service process-start trace leased (process provider only|legacy service...)`). While a display
    lease is held the process consumer still receives the display events, as before. Tests:
    `ElevationTraceLeases.*`.
  - A display-trace lease alone does not establish process-provider readiness. After acquiring it,
    `Client::AcquireProcessTrace` queries `Status` for `kProcessStartTraceCapability`; the service reports
    this bit only for an acquired session with successful kernel-process enablement. Older services omit
    the bit. Missing readiness releases the lease and selects the ordinary fallback, without changing
    protocol version, message sizes, or the display consumer's existing lease contract.
  - If consumption ends later (service stop/restart or ETW error), `ServiceEtwFallback` joins/releases the
    consumer on the manager's owning thread, starts native discovery, and rescans processes and launch
    hosts to cover the handoff. The native fallback stays active for that manager's lifetime. A failed
    fallback start remains pending for a later Update; diagnostics log state changes with repeat counts.
    `ProcessStartEtwLifecycle.*` exercises legacy/provider refusal, lease ownership, consumer shutdown,
    failed handoff retry, and the single rescan through controlled session operations.
  - Until 0.1.6654 the fallback was `__InstanceCreationEvent WITHIN 0.5 WHERE TargetInstance ISA
    'Win32_Process'`. That was replaced with `ce::process_start::Poller` to eliminate WMI CPU load.
  - **Early loader initialization (`ERROR_PARTIAL_COPY`) injects immediately:** CE now enumerates a
    target's modules early enough to encounter `ERROR_PARTIAL_COPY` (299), which occurs while the
    target's PEB module list is still being built during early loader initialization. Previously,
    the probe slept 3x20 ms retrying the probe for diagnostics, which actively surrendered the loader
    window and let the target reach `Phase::Complete` before injection. With `loader_init_apc`,
    `ERROR_PARTIAL_COPY` is treated as immediately ready without any sleep delay: the injector injects
    immediately while the target is in `Phase::Initializing`, queuing `LoadLibraryW` on the target's
    startup thread before the image entry point and `slInit` can run.
- **The kernel32 loader/process-creation hooks are installed in `DllMain`, before the graphics IAT
  work.** `InstallKernel32LoaderHooks` (`hook/runtime/main_injection.cpp`) runs twice: once from `DllMain`
  ahead of `InitializeWrapperHooks`, and once on the hook thread. The second pass is not redundant -
  IAT patching only reaches import tables that exist when it runs, so modules mapped in between need
  it repeated, and `PatchIATAllModules` is idempotent per slot. The first pass is the one that
  matters for coverage: the loader hook is the cheapest hook CE installs and the one whose value
  decays fastest, because anything mapped before it exists can never be redirected. In
  `20260918_162809` CE's DLL was live at 19:53:39.190 but the loader hooks did not go in until
  19:53:39.520 - 330 ms of DXGI/D3D10/D3D11/D3D12 patching stood in between. DllMain safety is the
  same argument the graphics IAT hooks already rely on: it resolves addresses in an already-loaded
  kernel32 and writes import slots, loading nothing, so it cannot re-enter the loader.
- **The native loader hook precedes config I/O and all worker preloads** (verified 2026-10-10).
  `InstallLowLevelLoaderHook` in `main_injection.cpp` runs at the beginning of `HookThread`, outside
  DllMain's loader lock, with a retry at the beginning of `InstallHookThreadHooks`. Trampoline publication
  uses `InlineHook::InstallPublished`; an installed route is reused. The early redirect reads the
  injector's published configuration until local config is loaded. Streamline/runtime modules retain
  their original kernel32 imports, so the DllMain IAT sweep does not cover their native core loads.
  In session `20261009_203546` both cores loaded 78-100 ms before the old Ldr hook; every configured
  sl.* redirect was then refused to avoid mixing versions. `EarlyLoaderBootstrapTest` checks the
  production ordering; `FlowLoaderBootstrap` loads a vendor-path fake core through native LdrLoadDll
  before full hook installation and verifies that only the configured physical image maps.
  Already-mapped foreign cores, cross-generation redirects and duplicate-runtime refusals remain
  protected. Session `20261010_112108` verified this core/plugin fix but exposed the separate static-interposer
  case; see `startup-runtime-overrides.md`. Actual game/other-overlay verification is still required after installation.
- **Every IAT slot write must hold `g_PatchLock` across VirtualProtect/write/restore, because page
  protection is process-wide state.** `PatchIAT` changes a page to `PAGE_READWRITE`, writes one
  pointer with `InterlockedCompareExchangePointer`, and puts the old protection back. Two of those
  sequences interleaving on the same page destroy each other: A unprotects, B finishes its own patch
  on that page and restores `PAGE_READONLY`, A's CAS then writes into a read-only page and takes
  `0xC0000005`. Until this was fixed the lock was taken *after* the unprotect and covered only the
  `g_PatchedEntries.push_back`; `RestoreIAT` and `ShutdownIATHooks` always held it across all three
  steps. CE really does patch from more than one thread - the hook thread's
  `PatchIATAllModulesFiltered` sweep, and `main_redirect.cpp:PatchLateLoadedCreateProcessImports` on
  whichever game thread mapped a module - and in Strange Brigade session `20260920_224536` both
  reached `steamclient64.dll`'s adjacent `CreateProcessA`/`CreateProcessW` thunks inside the same
  millisecond and killed the game before it drew a frame. The guard has to start *after*
  `TryGetTrackedOriginalForPatchedEntry`, which takes `g_PatchLock` itself: it is a plain
  `std::mutex`, so re-entering it parks the thread forever.
  `tests/test_iat_patch_serialization.cpp` pins the ordering, that the lock is not released inside
  the write window, that the other two writers keep their shape, and that the mutex stays
  non-recursive.
- **Vulkan late injection depends entirely on the implicit-layer registration being resident, because it cannot be repaired in-process.** The Vulkan loader composes a process's layer chain exactly once, inside `vkCreateInstance`, from `SOFTWARE\Khronos\Vulkan\ImplicitLayers` as it reads at that moment. CE's whole Vulkan present/overlay path lives in `VK_LAYER_CE_overlay.dll`, not in the injected hook DLL, so a title that started without the layer in its chain can never gain an overlay later no matter how the hook is injected. `runtime/platform/main_vulkan_residency.h` therefore registers at controller startup and **never unregisters**; there is deliberately no destructor, no `Unregister()`, and no `ApplyRegistrationPlan(plan, false)` on any controller teardown path (`tests/test_vulkan_layer_registration.cpp` asserts all of that). Until 0.1.6156 this was an `ScopedVulkanRegistration` RAII that unregistered on exit, which made Vulkan late injection structurally impossible: session `logs/20260818_224257` (Strange Brigade Vulkan started before CE) contains no `vulkan_layer*.log` at all because the layer DLL was never loaded, `vulkanLayerActive` never got set, and the hook fell through to the D3D path with no overlay.
- **Discovery compatibility is judged on the compiled layout, never on build identity.** Residency makes the Vulkan layer the one CE component that is routinely a *different build* from the host that later wakes it, so `ValidateDiscoveryInfo` checks `DiscoveryInfo::abiSignature == SHARED_MEMORY_ABI_SIGNATURE`; `buildNumber` is diagnostics only. Until 0.1.6162 it required exact build equality, which stranded every resident layer as soon as CaptureEngine was rebuilt or updated while a Vulkan title was running: the layer could not read the whitelist, could not reach the host, and could not even resolve `logsPath` to say why, so the session contained no `vulkan_layer*.log` at all and looked identical to "the layer was never loaded" (session `logs/20260818_231619`, reproduced deliberately with host 6157 against a resident 6156 layer). The first 16 bytes of `DiscoveryInfo` (`injectPid`/`magic`/`buildNumber`/`abiSignature`) are a cross-build contract and their offsets are asserted; nothing past them may be parsed until the signature matches. `ComputeSharedMemoryAbiSignature` therefore also covers `sizeof(DiscoveryInfo)` and the `processWhitelist`/`logsPath` offsets. **Any semantic change to what these shared fields mean must bump `SHARED_MEMORY_VERSION`** — which renames every mapping and event — because the build number no longer keeps incompatible builds apart.
- **The selected profile target is published before injection.** `DiscoveryInfo::profileTargetPid` is distinct from hook-owned `sourcePid`: the former identifies the exact PID whose profile the host selected in the pre-injection callback, while the latter proves remote `LoadLibrary` completed and the hook connected. A non-whitelisted direct child Vulkan renderer may inherit only when its parent PID equals one of those published identities and the parent executable still exactly matches the discovery whitelist. This closes split-renderer startup without a polling delay or executable-specific bridge rule. The field was added with shared-memory version 46 because the discovery layout is part of the compiled ABI.
- **The inherited-renderer claim is scoped to the process tree that published it, and only that tree stands down.** Once the Vulkan layer proves the current process is the direct child renderer of the profiled client, it publishes `CaptureState::inheritedRendererClaim` (ABI 49): the renderer PID packed together with the client PID the proof was made against. `ce::vulkan_renderer_policy::ShouldApplyProcessLocalRuntimeOverrides` then hands process-local NGX/Streamline work - the `dlss_*_dll_path` / `streamline_dll_path` preload and `LdrLoadDll` redirect, and the `ShowDlssIndicator` registry answer - to that renderer alone, and *only its own client* gives them up. Until ABI 49 the record was the renderer PID by itself, which made it a session-wide claim: only the publisher can clear it, and a renderer terminated without running `LayerIPC_Shutdown` never does, so a dead PID silenced the runtime overrides of every game launched afterwards. Session `logs/20260829_220520`: a stale `NvRemixBridge.exe` claim (Portal RTX, PID 12072, published 22:05:30) made Talos Reawakened skip `dlss_rr_dll_path` at 22:06:25 and load its own bundled `nvngx_dlssd.dll` 310.6 while CE still injected the profile's `dlss_rr_preset=f`; NGX `CreateFeature` for feature 13 then read through a null pointer inside `nvngx_dlssd.dll`. Restarting CaptureEngine recreated the mapping and the identical launch worked (`logs/20260829_221333`, where the preload and indicator both arm). The gate is also evaluated inside the `LdrLoadDll` redirect hook under the loader lock, so it must remain one shared-memory load - process enumeration there is a deadlock hazard, which is why the claim carries the client identity instead of the reader deriving it. The host sensor loop additionally reaps a claim whose renderer is provably absent from a successful process snapshot; that is hygiene for other readers of the field and never the guard.
- **Vulkan ownership and hook-to-layer DLSS FG state obey the same process-tree rule (ABI 53).** `CaptureState::vulkanLayerClaim` packs renderer/client PID; present tick, present thread, and overlay-active publications are tagged with that renderer; `DLSSState::fgPublication` coherently packs publisher PID, active state, and multiplier. Direct renderers use their PID in both claim halves, while an inherited child accepts publication from either exact half. Every DXGI/D3D/OpenGL/watchdog reader checks its own PID against the claim, and the Vulkan layer rejects FG state outside that tree. Session `20260901_174634` supplied the failure pair: Portal RTX's child left global Vulkan/DLSS state behind, Filter Tester displayed stale DLSS FG, then Talos DX12 treated the foreign Vulkan bit as authoritative and bypassed its DXGI hooks. Owner-only teardown and dead-renderer host reaping are cleanup; the scoped read is the correctness guard when a publisher is hung or terminated without shutdown.
- A resident layer that really is incompatible reports itself through `LayerReportIncompatibleDiscovery`, which writes one line to `<layer dll dir>\logs\vulkan_layer_incompatible.log` naming both builds and both layout signatures. It cannot use any normal log path, because all of them sit behind a discovery mapping it must not parse; without this the only symptom is a missing overlay and no output anywhere.
- **Vulkan layer membership is decided at negotiation (2026-09-23).** With a compatible host published, `vkNegotiateLoaderLayerInterfaceVersion` admits only processes allowed by `LayerIPC_IsProcessEligibleByCurrentHost`; other processes return `VK_ERROR_INITIALIZATION_FAILED` and the loader can create the instance without CE. DllMain no longer pins the module; negotiation pins it only after admission. This host-present gate keeps CE out of profiles marked `dll_injection=never` and other non-target applications. With no host published, the layer admits exactly the executables in the whitelist the inject child persisted as the REG_MULTI_SZ value `HKCU\Software\CaptureEngine\VulkanLayerTargets` (`PersistVulkanLayerTargetList` writes, `IsListedAsResidentTarget` reads, both through `common/graphics/vulkan_layer_target_list.h`). **The list must never be located relative to either module:** the layer runs from a versioned staging copy (`vulkan_layers\b<build>`, `common/graphics/vulkan_layer_registration.cpp`) that the injector does not know and that a resident older-build layer does not share with a newer host. The first version wrote `vulkan_layer_targets.txt` beside `captureengine.exe` and read it beside the staged DLL, so every Vulkan title started before CaptureEngine was declined and could not late-wake; `tests/test_vulkan_layer_target_list.cpp` guards the shared location. No-host decisions are not logged at all: layer logging requires a published host (its debug flag and session logs path), so the end-to-end check below is the diagnostic for that path. Stale-risk: an elevated host running under a *different* account than the game writes that account's HKCU. The participating-target dormant path still uses passthrough metadata and wakes on the next present after host reactivation. `DISABLE_CE_VULKAN_LAYER=1` and `layer_register.exe --unregister` (which also deletes the persisted list) remain the explicit controls.
  - **Inherited-renderer proof is PID first (2026-10-15).** With a host published, every non-whitelisted Vulkan process used to take a machine-wide `CreateToolhelp32Snapshot` during negotiation, even with no target active. `IsProcessEligibleByDiscovery` now reads its own parent PID from `NtQueryInformationProcess` (`common/platform/process_parent.h`, header-only because the gate links no CE library), stops unless `IsParentAPublishedTarget`, and only then opens that one parent for its name, refusing a parent created after the child (`ParentPredatesChild`, reused PID). The snapshot remains only as the fallback when ntdll does not answer or the matched parent cannot be opened. Decisions are unchanged. Tests: `VulkanLayerGateRegression.{OnlyAPublishedParentPidIsWorthResolving,KernelRecordParentMatchesTheSnapshotParent,NonTargetProcessesNeverSnapshotTheMachine}`.
  - **`dll_injection=never` does not keep the gate out of a Vulkan process.** The resident implicit-layer registration maps the small gate into every Vulkan process on the machine, also with CaptureEngine closed; it declines and hooks nothing, but it appears in the module list (anti-cheat module scans see it). CE binaries are not Authenticode-signed. `DISABLE_CE_VULKAN_LAYER=1` in that game's environment is the per-title opt-out; removing the registration would end late attachment to Vulkan games.
- **The manifest names a negotiation gate, not the full layer (2026-09-23).** Declining at negotiation still let the loader *map* the library first: every Vulkan process on the machine loaded the 1.5 MB `VK_LAYER_CE_overlay.dll`, pulled in dxgi/user32/gdi32/winmm/version, ran its static initialization and held a file lock, only to be declined. The staged manifest now names `VK_LAYER_CE_gate[_x86].dll` (`hook/vulkan_layer/layer_gate.cpp`; imports kernel32/advapi32 and the CRT only). It decides with `layer_participation.cpp`, the same unit the full layer uses, and only for an admitted process loads the full layer from its own directory and returns the full layer's negotiation result, so the loader then calls the full layer directly. When the full layer declines anyway (a host appeared in between), the gate releases it with `FreeLibrary`. The full layer still decides again itself and stays correct when loaded directly. **The gate must export `vkNegotiateLoaderLayerInterfaceVersion` only:** current Vulkan-Loader skips a layer whose negotiation fails (`loader_create_instance_chain`), but a gate that also exported `vkGetInstanceProcAddr` could be chained by a loader that falls back to that export. `tools/verify_vulkan_layer_exports.py` fails the build on either a missing or a forbidden gate export, and the manifest's `functions` block names negotiation only. `LayerManifest::IsUsable` requires both images; a full layer without its gate is not registered. End-to-end: `testapp/run_vulkan_layer_participation.py` (run by `--verify-runtime`, x64 and x86) probes `vulkan_test.exe --probe-ce-layer`, which reports which layer images are mapped, under a whitelisted and an unlisted executable name, with CaptureEngine running and then killed. It also checks that the persisted list names the test app, and refuses to run the no-host cases while any process still holds the discovery mapping. Not yet run on hardware.
- **Because it is implicit, the layer may never fail a call on account of its own bookkeeping - inertness is not a property of the whitelist check, it is a property of every entry point.** Until 0.1.6177 `Capture_vkCreateDevice` resolved the owning `VkInstance` *before* consulting `g_LayerState.whitelisted` and returned `VK_ERROR_INITIALIZATION_FAILED` when the lookup missed, so a dormant layer broke `vkCreateDevice` for every device-group application on the machine with CaptureEngine closed (Red Dead Redemption 2, session `logs/rdr2crash`; reproduced standalone). Ownership now resolves through `hook/vulkan_layer/vulkan_instance_registry.h` - enumerated handle, then the loader dispatch key (`*(void**)handle`, the same value on a `VkInstance` and all its `VkPhysicalDevice`s, and on a `VkDevice` and all its `VkQueue`s), then the sole live instance - and an unresolvable instance degrades to handing the application's own `VkDeviceCreateInfo` to the next link, never to an error. **Both `vkEnumeratePhysicalDevices` and `vkEnumeratePhysicalDeviceGroups`(`KHR`) must stay wired into `vkGetInstanceProcAddr`**: a Vulkan 1.1 multi-GPU-aware engine may use only the group entry point, and CE never sees the classic one. `tests/test_vulkan_instance_registry.cpp` holds the regression and the source-policy guard.
- `RepairOwnedRegistrations` prunes only *superseded* CE entries (a previous install directory, the wrong HKLM registry view, a manifest no longer on disk) and retains the entries this instance is about to rewrite, so the live registration is never momentarily absent for a title starting right now. `SelectStaleOwnedEntries` is the pure policy behind it and matches CE manifest file names only — a foreign implicit layer in the same key is never eligible for deletion. **`BuildRepairScopes` visits each physical key once:** WOW64 redirects `HKLM\Software` but *shares* `HKCU\Software`, so both HKCU install targets (x64 and x86) write the same key and its single scope retains both manifests; the two HKLM views stay separate scopes, each retaining only its own architecture. Until 2026-09-26 the repair treated HKCU/64 and HKCU/32 as two keys, so each pass deleted the other architecture's live entry as a "wrong-view" leftover and both stayed absent for ~18 ms, through artifact staging, on every CE start (`logs/20260926_044427`). `tests/test_vulkan_layer_registration.cpp` covers the scopes and checks the shared-view premise against the running OS (`HKCUSoftwareIsSharedBetweenRegistryViews`). The repair logs one `[VulkanReg] Owned-entry repair <scope>: retaining N ..., pruning M` line per scope.
- **Vulkan layer registration is decoupled from the installation tree via runtime staging.** Registering `installed/captureengine/` directly caused external non-whitelisted processes (Explorer, Chrome, Discord, `DataExchangeHost.exe`, etc.) to map `VK_LAYER_CE_overlay.dll` into their address space whenever any Vulkan enumeration occurred. This held file locks preventing replacing or rebuilding `installed/captureengine/` binaries even when CaptureEngine was closed. `BuildRegistrationPlan` and `ApplyRegistrationPlan` (`common/graphics/vulkan_layer_registration.{h,cpp}`) stage layer manifests and DLLs into `%LOCALAPPDATA%\CaptureEngine\vulkan_layers\b<build_number>\` (or `%PROGRAMDATA%` when elevated), registering the staged manifest paths in the registry. External processes lock only the staged copy in AppData, leaving `installed/captureengine/` completely unlocked. Since the negotiation gate (above), non-target processes map and lock only the staged gate; the staged full layer stays locked only by processes that were admitted. `CleanupStaleStagingDirectories` automatically prunes older `b*` staging folders during startup, gracefully retaining any directory whose DLL is still locked by a surviving external process.
- **Only the layer and the gate are staged; the hook DLL never is, so a split renderer finds it through a pointer file (2026-09-29).** For a title whose 64-bit renderer is a child of the profiled client (Portal RTX: `hl2.exe` -> `NvRemixBridge.exe`), the layer loads `capture_hook_x64.dll` into the renderer itself (`hook/vulkan_layer/layer_renderer_bootstrap.cpp`) so `dlss_*_dll_path`, `streamline_dll_path`, `dlss_*_preset` and `dlss_debug_overlay` act where DLSS/Streamline actually run. It used to look for the hook beside its own DLL - which is the staging copy - and failed with `error=126` on every start, while the client had already stood down because the layer had published the inherited-renderer claim: nothing applied the overrides, and the only trace was one `Inherited renderer bootstrap: failed to load` line in `vulkan_layer.log` (session `logs/20260929_033904`: AF applied by the layer, no `NvRemixBridge.exe` line in `hook_debug.log`, `Runtime preload: skipped because inherited child renderer PID ...` in the client). The hook cannot simply be staged as well: it reads `config.ini`, writes crash dumps and loads its wrapper DLLs from its own folder. `StagePlanArtifacts` therefore writes `VK_LAYER_CE_host_directory.txt` (UTF-8, one absolute directory, atomic temp+rename, skipped when staging == install dir) beside the staged layer, and `ce::vulkan_layer_host_directory::HookLoadCandidates` (`common/graphics/vulkan_layer_host_directory.h`) tries that directory first and the layer directory second (development layout). The pointer lives beside the layer on purpose, not in `DiscoveryInfo`: the staging directory is the trust anchor the loader already gave the layer DLL, whereas a path published in shared memory would let any same-session process that creates the mapping before CE names the DLL an elevated game loads. It also needs no `SHARED_MEMORY_VERSION` bump. The load goes through `ce::security::LoadLibraryFromSecurePath`; only fully qualified, `..`-free directories are accepted. `LayerBootstrapInheritedRendererHook` returns `Ready`, `NotReady` (loaded, no readiness within 15 s; the claim stands, the hook may still finish) or `HookUnavailable` (no candidate loaded); on `HookUnavailable` `LayerIPC_Init` withdraws the claim (`ReleaseInheritedRendererClaim`) so the client keeps its overrides instead of standing down for a renderer that cannot take over. Diagnostics: `Inherited renderer bootstrap: loaded <path>` / `hook candidate <path> is not a file (error=N)` / `<path> exists but LoadLibrary failed (error=N)` / `failed to load ... will NOT apply in this renderer`, and `[VulkanReg] Staged host directory pointer: <file> -> <dir>` in the controller log. Tests: `tests/test_vulkan_layer_host_directory.cpp` (path policy, staging behaviour, source guards) and the updated `InheritedRendererBootstrapsRuntimeOverridesBeforeVulkan`. Open question: the layer does not repeat the injector's `ValidateDllSecurity` ACL / production Authenticode check on the hook it loads (unchanged from the earlier same-directory bootstrap; the pointer's trust anchor is the staging directory, not a signature). Stale-risk: verified on Linux under Wine (11 tests) and by MinGW syntax checks of the layer only; the end-to-end check is the next Portal RTX session, which must show `loaded ...capture_hook_x64.dll`, `process-local graphics runtime overrides ready before Vulkan initialization`, and `NvRemixBridge.exe` lines (`Inherited renderer: synchronized process-local DLSS/Streamline profile controls`) in `hook_debug.log`.
- **`CheckAndInstallHooks`'s Vulkan decision must stay re-openable on layer ownership.** On late injection the resident layer only wakes after CE signals its per-PID reactivation event, which normally lands *after* the hook thread has already weighed D3D evidence. A process such as Strange Brigade Vulkan has `d3d12.dll` loaded, so the first evaluation latches "not Vulkan"; if that latch were permanent the DXGI present/resize path would keep doing CE work for the rest of the process while the layer owns presentation. The gate is therefore `!s_checkedForVulkan || s_vulkanActive || vulkanLayerOwned`. Only ownership re-opens it — re-opening on plain `vulkan-1.dll` presence would restore the RoboCop DX12 regression the latch exists to prevent.
- The delayed-injection thread polls for graphics API readiness and tries to detect `d3d12.dll` with `EnumProcessModules()`.
- If `d3d12.dll` is detected, the current logic waits for a short additional settle window before attempting injection.
- If module enumeration fails, the injector logs the failure and injects anyway; `ERROR_PARTIAL_COPY` (module list still being built during loader init) injects immediately. The `Injecting (...)` line states what the probe established (`ce::injection_policy::GraphicsProbeLabel`): `D3D12 detected`, `no D3D12 module loaded yet`, or `graphics API not probed` - never a guessed API (session `20261014_204616` mislabelled Witcher 3 as non-D3D12).
- Pending startup-scan injection is processed while `InjectionManager::Update()` owns the injection mutex. Any already-injected / recently-failed checks from that loop must use the locked variants instead of public helpers that re-lock the same mutex. `ShouldLaunchPendingInjection(whitelisted, alreadyInjected, recentlyFailed)` captures the intended gate: launch only for a live whitelisted process that is not already injected and not in the recent-failure window. Healthy logs include `Launching deferred injection thread for ...` shortly after the startup scan sees a whitelisted target.
- Host generations use a global host-stopping event plus target-PID-specific DirectX/OpenGL and Vulkan reactivation events. CaptureEngine retains each target-event handle while injection is pending/active, so a signal sent before `LoadLibrary` completes cannot disappear. The resident side consumes an old signal before attempting discovery/IPC reconnection; a newer host signal arriving during that attempt therefore remains set for the next attempt.
- Closing CaptureEngine performs a cooperative **resident deject**, not a remote `FreeLibrary`. The hook/layer first enters dormant pass-through, disables capture/overrides, releases host-bound API capture resources, clears its old source publication, and acknowledges dormancy. Vulkan retains only the dispatch, queue, and swapchain metadata required for correct forwarding and later reactivation. The image, COM wrappers, trampolines, and saved foreign-chain targets remain mapped until process exit because forcibly unloading them cannot be made safe while game or third-party code may retain those addresses. A later CaptureEngine process can reactivate the same resident image.
- The Vulkan layer pins its own module before starting its process-lifetime host watcher. That watcher and its proc-address entry points must never execute from an image that a loader reference-count transition can unmap.
- IPC reconnection atomically publishes the new generation's shared mapping. Prior generation views/handles are deliberately retained until target exit so an already-entered detour cannot dereference unmapped memory while shutdown races it. This is bounded by host restarts within one game process, not a per-frame allocation.
- DirectX 8/9/11/12, DDraw, OpenGL, DXGI wrappers, and Vulkan Present entry points all check the dormant/shutdown state before CE work and forward to the exact saved predecessor. API `OnHostDisconnect` paths serialize teardown of host-owned capture transports with their capture mutexes; OpenGL defers context-owned deletion to the owning GL context.
- **Process exit latches the same dormant state.** `DllMain(DLL_PROCESS_DETACH, lpReserved != NULL)` and the `atexit` handler registered at attach both call `RequestHookShutdown()` (a lock-free store, loader-lock safe) in addition to `g_ProcessTerminating`. Either one runs before this module's globals are destroyed - `atexit` is LIFO and registers after the namespace-scope constructors - so no guarded entry point can read CE state that teardown has already released. Until 0.1.6143 only `g_ProcessTerminating` was set here, and `HookIsShuttingDown()` stayed false for the whole of `LdrShutdownProcess`: hooks that other modules' detach routines call (version.dll opens resource-only images with `LoadLibraryExW`, foreign overlays probe modules from their own detach paths) still ran full CE work. Wukong `20260817_052857` faulted that way in `GetRedirectedPath` on the already-destroyed `AppConfig`.
- The hook's `AppConfig` (`g_pLocalConfig`) is constructed once into module storage by `EnsureLocalConfigAllocated` and **never destroyed**. CE's hooks stay callable until the process dies and the image is pinned, so anything CE owns for the process lifetime must outlive static destruction rather than rely on destructor ordering; the OS reclaims it when the image is unmapped.
- `inject_main.cpp` sets shared runtime flags so the controller-side pseudo-overlay suppresses itself while the injected overlay handoff is pending or active.
- Fresh application routing comes from named `[Profile.*]` sections. `video_capture=inject` implies the injector's full video/overlay/graphics route without a second setting; WGC, DXGI, and no-video sources normally remain non-injected. Optional `dll_injection=always` selects overlay/graphics-only injection for those non-injected sources, while `never` blocks injection and `when_needed` remains accepted as the redundant default spelling. Legacy `injection_mode`, `injection`, `whitelist`, and `overlay_whitelist` remain parser inputs with their historical behavior.
- Hook-side video publication is a separate runtime decision. The raw `captureRequested` bit remains the recording/session signal used by REC UI and capture-synced policy, while `kCaptureRuntimeFlagInjectVideoCaptureRequested` is set only while the active video path consumes injected frames. The injector clears this path flag before publishing every new start request and again on stop, so an interrupted prior media session cannot leak stale inject publication into a screen-grab start. WGC/DXGI recordings therefore keep injection features without paying for unused injected texture copies.
- With global `capture_method=auto`, an explicit `video_capture=inherit` profile normally resolves to inject and resolves to WGC when `dll_injection=never` is set. Explicit per-profile WGC/DXGI/none routes override that global choice. New DLL-only profiles that omit `video_capture` have no video route; compatibility injection keys retain their historical implicit inherited route. During a live inject-to-WGC fallback, inject publication remains enabled until WGC first-frame proof; the media coordinator clears the inject-video flag only after committing the WGC path and before stopping the inject capture pipeline.
- In current wrapper builds, DX12 hook bootstrap is for state tracking and `ExecuteCommandLists` tracking. Present and `ResizeBuffers` interception comes from wrappers rather than DXGI vtable hooks.
- In wrapper builds, DX12 hook init is deferred until real D3D12 device creation is observed. In no-wrapper builds, the hook instance is initialized more eagerly so late injection does not miss the recovery path.
- **An Agility factory request is early D3D12-use evidence, not renderer ownership.** The signal
  latches when the application calls `ID3D12SDKConfiguration1::CreateDeviceFactory`, before that
  runtime call begins, or when an application-routed `D3D12GetInterface` returns a device factory
  directly. Merely loading `d3d12.dll` or querying SDK/debug/tool interfaces does not qualify.
  `CheckAndInstallHooks` uses the evidence to suppress only synthetic D3D9, DX8, and OpenGL
  bootstrap while D3D12 starts. The ordinary device/queue/swapchain observations still own renderer
  selection. The factory is intercepted before it reaches the application, and
  `ID3D12DeviceFactory::CreateDevice` marks definitive device evidence before any device-vtable
  work. This prevents unrelated OpenGL entry patches from quiescing the renderer during a late
  D3D12/FSR startup without making plain runtime presence authoritative. This is still a useful
  optimization, but build 0.1.6515's `20260909_063715` second launch proved it was not sufficient:
  CE's remaining synthetic hardware bootstrap and other process-wide hook transactions still
  overlapped D3D12/FFX startup.
- **The temporary Present/ECL discovery stack is software-only and thread-local.**
  `DX12_InstallHooksViaTempSwapchain` obtains WARP with `IDXGIFactory4::EnumWarpAdapter`, passes that
  adapter to `D3D12CreateDevice`, and has no hardware-adapter fallback. It bypasses existing foreign
  factory/device entry jumps; inability to construct the bypass rejects only this synthetic route.
  The thread-local internal-probe scope excludes its device/factory/swapchain callbacks from
  application D3D12 evidence, device sampler hooks, Present-hook recursion, and queue/swapchain
  tracking. The removed process-global flag could hide a real game swapchain created concurrently.
  A standalone same-process probe found identical ECL, Present, and Present1 method addresses on
  WARP and hardware, so hook discovery does not need a vendor UMD device. The DX11/D3D10 temp probe in
  `DX11Hook::Init` follows the same rule since NVIDIA Smooth Motion aborted Witcher 3 DX12 when CE's
  hardware temp device ran vendor init concurrently with the game's (`present-interposers.md`).
- **A thread quiescence walks this process, not the machine.** `ThreadQuiescence` used to enumerate
  peers with `CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0)`. That flag ignores the process id it is
  given and always snapshots **every thread on the system**, so the cost tracked total system load
  rather than the game, and every peer thread stayed suspended for the whole of it. Measured per
  un-batched entry patch in Gothic II: 37-533 ms, 279-1249 ms per launch, a 5x spread between runs
  doing identical work, worst right after a boot when system thread count is highest
  (`installed/captureengine/logs/20260916_*`). The walk now goes through
  `ce::process_threads::WalkCurrentProcessThreads` (`hook/runtime/process_thread_walk.{h,cpp}`), which
  uses `NtGetNextThread` and is proportional to this process alone; the system snapshot remains the
  fallback and the tests' equivalence oracle. Its visitor is a two-pointer callable view, never
  `std::function`, because a second pass runs with peers already suspended and must not touch the
  heap. A quiescence that still takes >=8 ms logs `ThreadQuiescence: ... peer thread(s) suspended
  for ...`, bounded, with the route that produced it - previously that stall was only visible as an
  unexplained gap between the trampoline write and the entry patch.
- **Only a running peer can refuse suspension (2026-10-25).** `kSuspend` is non-retryable, so one
  refusing peer used to cost a late injection every patch for the process lifetime. The kernel refuses
  `SuspendThread` for two kinds of peer that are not running, and `ThreadQuiescence::ClassifyRefusal`
  recognizes both:
  - *Held:* another owner keeps it at `MAXIMUM_SUSPEND_COUNT` (127; `ERROR_SIGNAL_REFUSED`, 156).
    Heroes of the Storm keeps one of its own threads there (`HeroesOfTheStorm_x64.exe+0x2529D0`, tid 8976
    in `20261025_230718`; the maintainer's startup run hit it 18 s after launch), so every late-inject
    patch was refused: Present body/entry, CreateSwapChain*/ResizeBuffers*, SetColorSpace1, LdrLoadDll,
    FatalExitDump. A refused peer whose `ThreadSuspendCount` (class 35, limited rights suffice) is > 0
    is kept tracked with its handle open and never resumed. `ConfirmHeldPeersStillStopped` re-checks it
    after every other peer is suspended (its owner may have resumed it before the owner itself was
    suspended; then it is suspended like any peer), and its context is captured, so `IsRangeSafe` still
    refuses a patch over the instruction it is parked at. Log: `ThreadQuiescence: N peer(s) already held
    suspended by another owner (last tid=... count=... start=...)`.
  - *Exiting:* refused (`STATUS_THREAD_IS_TERMINATING`, Win32 `ERROR_ACCESS_DENIED`) from the moment it
    is marked terminated until its handle is signaled; it never runs user code again.
    `QueryThreadExitState` (signaled handle, else `ThreadIsTerminated`); kept tracked as `departed` with
    its handle open - closing it made every pass rediscover the thread (an unstable snapshot) and frees
    its id for reuse. Log: `skipped N exiting peer(s)`. Residual: after an external `TerminateThread` the
    target may run user code until its exit APC arrives (microseconds).
  This change was first attributed to exiting threads (commit 940112bd); that was wrong for HotS - its
  refusal log line then named the held thread. Any other refusal still fails closed and is named after
  resume: `ThreadQuiescence: live peer tid=... refused suspension (error=... start=module+0x...)`.
  `ToolThreadSuspension` (third-party preload) applies the same two rules. Tests:
  `ThreadQuiescenceRefusalTest`, `ThreadQuiescenceHeldPeerTest` (a real thread held at 127),
  `ProcessThreadStateTest`.
- **Which D3D12 evidence came first decides the DXUP route on a late inject.** `DX11 check #N` skips
  the DX11 hooks once `WasD3D12DeviceCreated()`; under DXUP the first evidence arrives at a varying
  moment (HotS `20261025_211938`: `d3d12Created=1 => skip`; `20261025_230718`: `=0 => INSTALL`, overlay on
  DXUP's D3D11 swapchain, label `DX11 (DXUP)`). `MarkD3D12DeviceCreated(source)` logs the first one once:
  `D3D12 use: first evidence from <source>`. With both routes hooked, the native output owns the
  frame (`api-translation-overrides.md`, late-inject marker).
- **The temp-swapchain Present-hook bootstrap refuses legacy-presentation processes.** Its only
  precondition used to be that `dxgi.dll` and `d3d12.dll` are *loaded*, which Windows arranges in
  plenty of processes transitively and which says nothing about presenting through either. Gothic II
  is a DirectDraw7 title logging `dx12Used=0` and still paid 650-1430 ms per launch - bimodal, so a
  variable startup stall - for a throwaway WARP device, command queue, window and swapchain it could
  never use. `ShouldSkipTempSwapchainForLegacyPresentationProcess` now refuses when ddraw/d3d8 are
  mapped with no D3D11/D3D10 module and no D3D11/D3D12 device observed. `d3d9.dll` is deliberately
  **not** a discriminator (modern DXGI titles map it transitively); a DirectDraw-to-DXGI wrapper
  (dgVoodoo2, DXVK) maps `d3d11.dll`, so those keep the bootstrap. The refusal is checked before the
  guarded route spends one of its 120 bounded attempts, and is re-evaluated every service pass.
- **Related inline entry patches share one short quiescence.** `InstallPublishedBatch` performs
  instruction decoding, trampoline allocation, RX/CFG finalization, logging, and callable-original
  publication while peers run. It then takes one stable thread snapshot, exact-range checks every
  candidate, and commits only unchanged original bytes. Unsafe candidates retry through the normal
  per-target transaction after resume. Fatal hooks, OpenGL swap exports, DXGI Present/Present1,
  DLSS registry probes, Streamline core exports per module, and NGX core exports use this path.
  NGX aliases publish every predecessor atomically before the shared entry becomes live. Existing
  foreign E9/FF25 chain rules, retained published trampolines, CFG policy, and independent fallback
  coverage are unchanged.
- **Configured runtime preloads retain their original position and semantics; continuous module
  observation precedes optional diagnostics.** `PreloadConfiguredGraphicsRuntimeDlls` explicitly
  notifies the feature hooks. The `LdrLoadDll` observer is armed immediately afterwards and before
  fatal-dump entry hooks, so FFX/Streamline loads on another thread cannot escape during that slower
  diagnostic phase. Session `20260908_201724` showed the old late-injected path enter its first real
  ECL and load the official FFX module while CE was still patching unrelated OpenGL exports.
- Target-profile resolution is cached by normalized process name inside the serialized publication
  state. Injection detection, hook-source handoff, overlay toggles, and later launches therefore
  reuse the same immutable resolved config instead of repeating the many Win32 INI reads. The
  normal `SetPublicationBaseConfig` startup/reload path clears the cache, so explicit config reload
  remains authoritative.
- Late injection must not feed the pre-ECL-hook warmup presents into the
  ECL-pattern FSR heuristic as "interpolated" evidence: until the game queue's
  ECL hook is live, every present looks zero-ECL. The heuristic only counts a
  zero-ECL frame after a real frame has been observed and only once per real
  frame (interleaved cadence), and a latched heuristic deactivates after 120
  consecutive real frames without interpolation evidence unless direct FFX API
  confirmation exists. Session `logs/20260811_211623` (Strange Brigade DX12,
  no FG) latched phantom `FSR_FG` from 12 warmup zero-ECL presents + 5 real
  frames and skipped the overlay forever with `scQueue=null`.
- Late injection into a game whose Streamline/DLSS-G modules are already
  loaded misses the Streamline FG signal and the runtime-ownership latch, so
  `g_StreamlineFGRunning` and `dx12_hook_g_FGRuntimeOwnsSwapchain` stay false
  even when the FG planner correctly classifies `DLSS_FG` (via the NVNGX
  `CreateFeature` hook). Two hazards follow, both fixed (builds 0.1.5921 +
  0.1.5922):
  1. The dedicated overlay queue must stay disabled for NVIDIA DLSS FG in the
     planner-only state: a backbuffer-drawing submit on it returns
     `DXGI_ERROR_ACCESS_DENIED (0x887A002B)` and removes the device (session
     `logs/20260811_214252`). `ShouldDisableDedicatedOverlayQueueForNvidiaFrameGeneration`
     covers both detection states and the submit sites reserve the dedicated
     queue for pure-offscreen lists (`ShouldUseDedicatedQueueForOverlaySubmit`).
  2. Queue routing must send the overlay's backbuffer draws to the
     swapchain-owning queue (`origGame`), not to the DLSS-G render queue that
     `g_CommandQueue` flips to at FG resume. Session `logs/20260811_221202`
     (build 0.1.5921) still crashed because the generic routing fallback
     (`scQueue ?: last ECL queue`) picked the render queue. Fix:
     `DecideSwapchainOverlayRouting` treats planner-classified DLSS FG
     (`IsDLSSFrameGenerationActive()`) exactly like the Streamline latch and
     routes pure DLSS to `kUseStreamlineOriginalQueue`.
  3. The FG multiplier report needs the Streamline feature exports hooked.
     Talos conveys 4x MFG exclusively via `slDLSSGSetOptions(numFramesToGenerate=3)`
     (no CreateFeature parameter carries it; `DLSSG.MultiFrameCount`/
     `FrameGenerationMultiplier` reads on the NVNGX params cover only games
     that set them). Under late inject the game resolved the feature function
     before injection and never re-resolves, so
     `ScanLoadedStreamlineModules()` must proactively run
     `TryResolveDLSSGFeatureHooks()`/`TryResolveReflexFeatureHooks()` after the
     loaded-module scan (build 0.1.5925) to inline-hook the cached
     slDLSSGSetOptions pointer; the next FG resume then flows through CE and
     the overlay reports the real multiplier (session `logs/20260811_230524`).
  At FG resume the warm overlay therefore keeps drawing on `origGame` with no
  reinit and no blank, matching the healthy startup sessions.
- **A swapchain created on a still-hidden window owes its queue capture to its
  first visible Present (2026-09-27).** Create paths skip every side effect for
  a hidden-window swapchain (helpers never show), but a game may create its real
  swapchain before `ShowWindow`. Talos in its "windowed" native-resolution mode
  (`logs/20260927_034946`, with or without Steam): `DetourCreateSwapChainGlobal`
  logged `Invisible-window swapchain`, no queue was captured, the first frame
  took the generic `scQueue ?: last ECL queue` fallback (`path=primaryQ`, the
  render queue, not the Streamline swapchain's queue), and the backbuffer draw
  hit `0x887A002B` on submit #1. UE then terminated (CrashReportClient, no CE
  dump). Fix: `ShouldBypassInvisibleWindowCreateSwapchainSideEffects` parks
  the create queue plus capture evidence (`deferred_swapchain_create_ledger.h`,
  `dx12_hook_deferred_swapchain_create.cpp`); PrepareFrame promotes it on that
  swapchain's first visible Present, ahead of TrackSwapchainAndSelectQueue's queue choice, replaying
  the create path's protected-FFX check and queue capture (not Present-hook
  refresh, wrapping, or cooldown). A visible create for the same HWND
  supersedes the record, and so does any successful create that returns the
  parked swapchain's address (`Ledger::Supersede`): that record belongs to a
  released swapchain. At promotion, a readable `GetDevice` queue or `GetDesc`
  output window that differs from the parked one discards it as a reused
  address (`discard-stale-identity ... presentedWindow=different`). HotS on
  DXUP (`logs/20261028_092712`) needed both: DXUP's 1x1 probe parked a hidden
  `B092C` swapchain on its queue, released it, the game's `80880` swapchain came
  back at the same address on another queue, `GetDevice(ID3D12CommandQueue)` was
  unreadable, so the dead record was promoted and the overlay's first submit
  from the probe's queue removed the device (`0x887A002B`) - the Talos failure
  again (fixed 957302ad). `No swapchain queue captured`
  logs the fallback with the swapchain's own queue (`DIFFERENT` = a create path
  that still captures nothing).
- Resident-hook reactivation re-binds all session-scoped diagnostics to the
  replacement host's log directory: the crash dump directory, the perf_metrics
  CSV (`PerfLogger::Init(..., true)` finalizes the old file and restarts frame
  numbering), and the cached `fps_limiter_trace.log` path. Session
  `logs/20260811_212728` previously wrote the perf CSV into the prior
  session's folder because these were initialized once at injection time.
  The direct-to-file log path (`HookLogImportant`, ring overflow, pre-IPC lines)
  is rebound first, right after `Reconnect()` (`RebindHookDirectLogFiles`,
  `common/logging/direct_log_file_sink.h`); the Vulkan layer rebinds
  `vulkan_layer.log` on every connection (`LayerRebindLogFile`). Until
  2026-10-25 both stayed in the first session (user session `20261025_212736`:
  2708 of 2725 hook lines missing). In a session that shows `Adopted resident
  hook`, lines older builds wrote directly are in the *previous* session folder.
- Reactivation also restarts CE's own background threads, whose loops park on
  dormancy (`hook/runtime/resident_worker.h`): `SystemMetricsCollector` (it
  republishes the adapter LUID; without it the sensors report `adapterLuid=0x0`)
  and the freeze watchdog (fresh heartbeat baseline plus startup grace, since the
  game presented without heartbeats while CE passed through). A worker that never
  noticed a short dormant window keeps running; a stopped or post-dump watchdog
  stays down. Owners must join a finished `std::thread` before reassigning it.
- **The DXGI present/resize "Vulkan pass-through" decision is evidence-based, not module-presence-based.** `hook/present/vulkan_renderer_policy.h` owns the decision: `HasD3DUsageEvidence` (D3D12/11 device creation, d3d12.dll/d3d11.dll presence, legacy D3D modules; under DXVK only a real D3D12 device counts) and `ShouldTreatVulkanAsActiveRenderer` (Vulkan layer ownership, or vulkan-1.dll loaded without D3D evidence). `CheckAndInstallHooks` publishes the result through `DXGIShared::SetVulkanActiveForDXGIPresentPath`, and `DXGIShared::IsVulkanActive()` (consulted by the DX12 present routing, Present1, and ResizeBuffers) reads that flag. A DX12 UE5 title that merely loads vulkan-1.dll as a transitive dependency (RoboCop: Rogue City, session `logs/20260809_134642`) must keep full DXGI processing and the overlay; the old one-shot `GetModuleHandleW(L"vulkan-1.dll")` latch permanently bypassed `HandleDX12ProcessFrame`, so the original game queue was never captured and PostSL activation never completed. The inner guards in `DX12Hook::Init` / `DX11Hook::Init` use the same flag, so late-loaded vulkan-1.dll cannot suppress hook installation in a D3D process.
- **Vulkan ownership is also a creation-time pass-through invariant.** NVIDIA's Vulkan ICD implements WSI with private DXGI swapchains. Hooks installed before renderer classification must therefore forward every `CreateSwapChain*` call with the original object identities and descriptors and perform no CE tracking, wrapping, queue hooking, shared-vtable mutation, or recovery. The resident `VK_LAYER_CE_overlay` module suppresses DllMain wrapper setup, the hook thread's speculative early factory hooks, and speculative `DX12Hook::Init` bootstrap (`ShouldSuppressSpeculativeDX12Bootstrap` in `hook/present/vulkan_renderer_policy.h`, `hook/runtime/main_install.cpp`, and `hook/d3d12/dx12_hook_main.cpp`, which defers before latching `s_InitDone` so a confirmed `ID3D12Device` still wins) before IPC and the first `vkCreateSwapchainKHR` claim are ready; `DXGIShared::ShouldBypassSwapchainCreateForVulkan` is the fallback for hooks retained from an earlier renderer state. Portal RTX session `20260825_190436` showed the previous violation directly: the call stack ran from Remix through CE `Capture_vkCreateSwapchainKHR`, NVIDIA WSI, CE's global/inline/deep DXGI detours, and finally `InstallPresentInlineHooks`. Module presence here means the CE layer module itself, not plain `vulkan-1.dll`, so the RoboCop evidence rule remains intact. The sole opt-in exception is the `vsync=fifo` synchronization-argument path documented in `graphics-overrides-and-frame-pacing.md`: it observes exact real objects through system method-body hooks, leaves every COM vtable/descriptor unchanged, and runs no overlay, capture, queue, wait, or recovery policy.
- **Zero-target setups keep `HKCU\Software\CaptureEngine\VulkanLayerTargets` cleared (2026-12-13).** `PopulateWhitelistCache` (`captureengine/injection/inject_config_publication.cpp`) persists `VulkanLayerTargets` only when `HasInjectableTargets(config)` is true and clears it otherwise, matching `VulkanLayerResidency(false)` so trace-mode test executables (`dx12_test.exe`, `dx11_test.exe`, `vulkan_test.exe`) stay in the running host's in-memory `SelectorPolicy` for `--launch` without repopulating `HKCU` on zero-target startups (`VulkanLayerTargetListTest.ZeroInjectableTargetsClearsPersistedListEvenUnderTraceLogging`).
- **A late attach to a Vulkan/OpenGL game sees only the driver's DXGI transport, and CE recognises it (2026-12-12, hardware pending).** Session `20261212_092059` (longshot-game.exe, NVIDIA, portable tray elevated): CE started with no targets, the game launched at 09:22:10 and was added from the Games page at 09:23:11; the startup scan injected 65 s late, so `VK_LAYER_CE_overlay` (loads only at the game's `vkCreateInstance`) never loaded. The injector logged "D3D12.dll detected" (the ICD loads d3d12.dll for its DXGI transport), `HasD3DUsageEvidence` held, `IsVulkanActive()` stayed false and the DX12 hook took the ICD's swapchain: overlay "DX12", hook log `Present1 originator=application module=nvoglv64.dll`, colour space `tracked=0` (see `screenshots.md`). Not the elevation service, not user error. Since `ce6225b4` the present-origin walk classifies the presenting module by its ICD exports (`vk_icdGetInstanceProcAddr`, `DrvSwapBuffers`/`DrvPresentBuffers`; never by name) in `hook/present/graphics_driver_transport_policy.h`; `graphics_driver_transport.cpp` tags the swapchain (DXGI private data, `[DRIVER TRANSPORT]` once each) and `ShouldApplyCePresentationPolicy` keeps flip-queue pacing, frame latency and buffer-count overrides off it (DOOM Eternal-class `vkDestroySwapchainKHR` deadlock risk) while overlay, capture and screenshots stay on. Label "Vulkan (via DXGI)"/"OpenGL (via DXGI)" (`dx12_api_label.h`), CSV api "Vulkan"/"OpenGL". DXVK/vkd3d keep their labels (a translation layer identified first wins); with the layer resident nothing changes. The scan now logs `[Scan] Late attach ...` per queued process, and the Games add answers `running` so the page asks for a game restart (`webui_running_programs.h`). Pending: a live late attach to a Vulkan HDR title, Dota 2's Vulkan build (user reported "DX12"; no session log yet, probably the same late attach).
- Inline-hook trampolines in a CFG-enabled x64 host begin on a `PAGE_TARGETS_INVALID` page, are built without write/execute overlap, sealed RX with `PAGE_TARGETS_NO_UPDATE`, and register only their aligned entrypoint. MinGW's Kernel32 import library lacks `SetProcessValidCallTargets`, so the exact export is resolved from already-loaded KernelBase/Kernel32 and invoked through one x64 `guard(nocf)` bootstrap wrapper. Do not turn that into a general unchecked-call helper or widen its use: the exception exists only because a normal dynamically resolved call is CFG-checked before it can register the new target. Session `20260716_013421` and a debugger reproduction proved the old indirect call fast-failed with subcode 10 in `InlineHook::FinalizeExecutableTrampoline` before hook initialization.
- Windows export suppression also makes some dynamically resolved system exports invalid guarded indirect-call targets even when their address is genuine. `IATHook::DetourGetProcAddress` therefore reaches the real API through the hook DLL's deliberately unpatched static `GetProcAddress` import, never a cached self-resolved function pointer. Supplied session `20260716_021732` and CDB sessions `20260716_022257`/`20260716_022313` put the resulting `FAST_FAIL_GUARD_ICALL_CHECK_FAILURE` in the old detour call while NVIDIA and Vulkan components initialized.
- **Repeated D3D11 loads do not imply a new importer.** `NotifyHookModuleLoaded` uses
  `InitializeD3D11Hooks(false)` to preserve pre-GetProcAddress export registration without
  its two process-wide IAT sweeps or the resolver sweep. Actual loader notifications and
  post-load observation offer `iat_hook_loaded_module.cpp` one module-local pass for the
  resolver and both D3D11 creation imports. Both paths share the bulk sweep's overlay,
  proxy, Streamline and CE exclusions. Loader-time slots must point to executable code;
  unresolved import RVAs are left for the post-load retry, never retained as originals.
  Bootstrap/service scans remain available. `FlowLateGraphicsImports` counts broad sweeps,
  checks repeated runtime loads, first resolution in a late importer, unresolved-slot refusal
  and overlay exclusions. Restoring old observation reproduced broad-sweep and lookup failures.
  Session `20261012_185851` showed repeated render-thread broad passes after late RTSS load.
- **Native image notifications own background discovery (2026-10-16).** Successful
  `LoadLibrary*`/`LdrLoadDll` calls can simply add a reference to an existing image. Once
  `LdrRegisterDllNotification` succeeds, `NotifyHookModuleLoaded` keeps its synchronous
  module-local import/vendor hooks but does not dirty overlay identity, enqueue UE scans,
  or signal service again. The native callback owns those load/unload edges; bootstrap
  snapshots cover images mapped before registration. Registration failure preserves the
  complete loader-return fallback. Coverage is published atomically after registration;
  no image-address cache, throttling, or delay substitutes for actual lifecycle evidence.
  `[HookThreadStages] loadReturns(coalesced/fallback)` counts both paths without per-load logs.
  HOTS session `20261016_170643` (0.1.7180) recorded hundreds of passes/s with the native
  notification count unchanged: about 6.8 s of service wall work over 17:09:33-17:09:42,
  and 7.7 s over 17:26:27-17:26:38. Source gaps reached 1.19/1.21 s, but correlation does
  not establish CE as their cause. `FlowLateGraphicsImports` exercises real load/unload/
  reload notifications, repeated references, pending UE discovery, immediate imports,
  unavailable-notification fallback, and uninterrupted overlay coverage. Live game retest pending.
- **Late native-DXGI factory discovery (2026-11-06).** `NotifyHookModuleLoaded` retries
  `InstallGlobalVTableHooks` after a `dxgi.dll` load, and `CheckAndInstallHooks` retries without
  requiring a DX12 hook instance/device. `GetSystemDXGIModuleHandle` stays path-qualified to
  Windows' system image; a local DXUP proxy must never satisfy native membership checks.
  A completed loader call may still be nested inside another DLL's DllMain. The shared installer
  checks `RtlIsThreadWithinLoaderCallout` before its install mutex and factory creation, deferring
  unsafe callouts to the existing notification/periodic hook-thread pass; ordinary load returns
  remain synchronous. An unavailable callout query also defers. `dx12_factory_bootstrap.h` owns
  this admission policy and also refuses bootstrap when Vulkan ownership is published or the
  CE Vulkan layer is resident before publication. Plain `vulkan-1.dll` presence is not a veto.
  `Dx12FactoryBootstrapTest` exercises loader deferral, resident-layer/published ownership
  bypass and immediate recovery with an injected environment. Mirror's Edge x86/DXUP/Steam
  session `20261106_151030` on 0.1.7433 verifies the ordinary late-load route: native DXGI was
  initially absent, resolved at 15:10:36.610, factory body hooks were ready at 15:10:36.646,
  the DX12 overlay drew below Steam's chain and logged 3,258 frames, and the game exited normally
  without a dump. This run had FG off and no recording; loader-callout and resident-Vulkan
  admission remain covered by injected-environment tests rather than that live run.
- **A missing `OriginalFirstThunk` means the loaded IAT contains resolved addresses, not name RVAs.** Old-linker modules are matched by exact resolved export address; an entry that already points at CE is accepted only through CE's tracked ownership record, while an unidentified foreign replacement is preserved. Normal name tables, descriptor/name RVAs, strings, and thunk walks are bounded to the loaded image and checked for readable memory before use. Gothic II/SystemPack sessions `20260914_151113` and `20260914_151846` exposed the old failure: `Shw32.dll` has `OriginalFirstThunk=0`, its first Kernel32 IAT value was the resolved `LoadLibraryA` address `0x766E1F70`, and CE added the module base `0x71D40000` then passed `0xE8421F72` to `strcmp`, crashing before a window existed. `IATHookImportTableTest` reconstructs that exact name-less layout and the malformed/foreign/tracked directions.
- **Pristine disk code is not executable at an arbitrary loaded image base until PE relocations are applied.** `ReadRelocatedImageBytes` maps bounded file RVAs and applies only the overlapping x86 `HIGHLOW` or x64 `DIR64` entries before deep/bypass resume comparison, decoding and copying; a moved image with missing, malformed or unsupported overlapping relocation data is refused. Gothic II follow-up `20260914_154220` proved the old failure exactly: the guarded system-DXGI bootstrap copied `A1 C0 86 0D 10` from disk into its x86 `CreateDXGIFactory1` bypass, then crashed at that trampoline reading preferred-base address `0x100D86C0`; the live operand was correctly relocated to `0x642E86C0` and the DLL relocation table names its RVA `0x38549` as `HIGHLOW`. Applied-relocation counts are logged so this path is diagnosable without another disassembly.
- Fatal-dump hook bootstrap is transactional with respect to callable originals: each surviving termination/fail-fast trampoline is atomically published before its inline target patch becomes live and before any IAT route can reach it. Fatal IAT patching is limited to application modules; modules anywhere under the Windows directory retain their original imports so forwarded system implementations cannot recurse through CE. Fallback calls use the hook DLL's own unpatched static Kernel32/ntdll imports, including a direct static `RtlExitUserProcess` fallback rather than the recursively equivalent `ExitProcess`. The bootstrap never publishes a raw dynamically resolved OS export as a callable original. Live exception-raising primitives (`RaiseException`, `RtlRaiseException`, `RtlRaiseStatus`, and `Nt`/`ZwRaiseException`) remain byte-identical to avoid a process-wide patch race; VEH plus application-import/dynamic interception retain diagnostic coverage. CDB sessions `20260716_023403`/`20260716_023432` proved the old ordering could route `OutputDebugStringA` through a suppressed exception export and fast-fail; all seven dumps in supplied session `20260716_025345` proved the old Rtl fallback recursively re-entered normal shutdown until `0xC00000FD`.
- **Hardware device-creation forensics are separate from the synthetic bootstrap.** The retained
  `ReportDeviceCreationFailure` helper can gather entry bytes/owners, Agility provenance, foreign
  modules, a null-output adapter/feature-level matrix, foreign-entry bypass comparison, and a
  conditional D3D11 cross-check without creating one hardware device per matrix cell. The WARP temp
  route deliberately never invokes that report because its hardware matrix would re-enter vendor
  initialization during the window this fix isolates.
- **Terminal WARP bootstrap failures are retried three times, then abandoned.**
  `DXGI_ERROR_UNSUPPORTED`, `DXGI_ERROR_SDK_COMPONENT_MISSING`, `E_NOINTERFACE`, and `E_INVALIDARG`
  describe a stable result. Transient failures such as `DXGI_ERROR_DEVICE_REMOVED` remain eligible
  for later recovery. There is no hardware fallback after the WARP budget.

## Working Guidance
- For DX12 games, prefer bootstrap-aware injection over eager process-start injection.
- Base injection and hook-init decisions on observed runtime state such as module load, device creation, and shared runtime flags instead of executable names.
- Keep the pseudo-overlay and injected overlay handoff explicit. The current tree already has runtime flags for this; extending those flags is safer than adding guesswork in UI code.
- Keep dejection cooperative and resident. Do not reintroduce remote `FreeLibrary`, self-unload timeouts, or freeing hook trampolines/mappings that foreign hooks or in-flight detours can still reach.
- Keep reactivation target-specific and generation-safe: reset/consume the current wakeup before the reconnect attempt, validate discovery and whitelist data with bounded reads, and retain old-generation address space until process exit.
- Keep recording/session state separate from the active video producer. New capture methods must not disable injection features, and screen-grab paths must not leave unused inject texture publication active.
- Log each bootstrap phase with enough context to reconstruct failures later: wait-loop start, D3D12 detection, fallback path, wait-loop exit, hook-init deferral, and overlay handoff state.
- For capture-method/injection separation diagnostics, look for `[Inject] Video method ... keeps injection active` and `[Media] Inject video publication enabled|disabled (...)`.
- When changing pending-injection scan logic, keep lock ownership explicit. Avoid calling public query helpers from code that already holds `injectMutex`; add or use locked helpers and policy tests instead.
- Preserve the one-call CFG registration bootstrap boundary when changing trampoline allocation or API resolution. The host CFG policy and the hook DLL's own CFG instrumentation must remain enabled; never solve a bootstrap failure by disabling x64 test-app CFG or marking whole trampoline pages valid.
- Preserve static-import fallbacks, publish every callable trampoline before activating its inline patch, and only then patch application-module imports to its hook. Do not patch Windows-directory module imports, translate the Rtl exit fallback into `ExitProcess`, cache dynamically resolved Kernel32/ntdll exports for guarded indirect calls, or inline-patch live exception-dispatch primitives during process-wide bootstrap.
- Do not treat the current polling sleeps as permission to add more timing bandaids. Existing polling is part of bootstrap orchestration; it is not a general-purpose fix for overlay or FG correctness bugs.
- When an explicit hardware-failure call site emits a `DX12 device-creation report:` block, use its
  entry-owner and adapter evidence before attributing the failure. Absence of that optional report is
  not evidence that the WARP bootstrap attempted hardware creation.
- Do not re-add an unbounded retry around device creation. If a new failure mode genuinely needs retrying, classify its HRESULT in `IsTerminalCreationFailure` instead of widening the budget.
- The WARP bootstrap must not become *application evidence* (`MarkD3D12DeviceCreated`, queue/swapchain
  tracking, device-creation report), but it must claim the shared D3D12Core vtables. All
  `ID3D12Device` and `ID3D12CommandQueue` objects in a process share one vtable each, so
  `DX12_HookQueueVTable(pQueue)` and `DX12_HookDeviceVTable(pDevice)` on the bootstrap objects cover
  the game's already-created ones. That is the only point early enough for the sampler/root-signature
  overrides: those objects are immutable once created, and a game that resolved `D3D12CreateDevice`
  before CE attached (the normal case - the injector waits for `d3d12.dll` to be present, and
  `patchResult=0` because nothing imports the export statically) has already built them by the time
  CE discovers its device from a command queue.
- CE may add a swapchain *creation* flag only where it also rewrites the application's later calls
  that DXGI validates against it. `backbuffer_count` adds
  `DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT`, and
  `dxgi!CDXGISwapChain::ValidateResizeBuffers` fails with `E_INVALIDARG` on any disagreement in that
  bit. The rule lives in `hook/present/swapchain_flag_policy.h`; the reconciliation must read the live
  `GetDesc().Flags`, never the current config. See `llm-wiki/log/recent.md` (2026-09-21).

## Open Questions / Stale-Risk
- Stale risk is medium because injection timing, resident lifecycle, and hook bootstrap are coupled to runtime behavior and can drift when wrapper or startup logic changes.
- Vulkan capture after a truly late host activation can require swapchain/device recreation if the already-created device did not enable CE's external-memory extensions. Overlay/pass-through activation does not have that restriction.
- Re-check this page after changes to `InjectionManager`, lifecycle event names/order, IPC mapping ownership, runtime handoff flags, or graphics hook bootstrap conditions.
