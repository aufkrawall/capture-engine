# Overlay FG Status

Last cross-checked: 2026-12-21 (one owner for the DLSS FG factor; FSR self-heal only while DLSS FG is off); 2026-12-20 (FFX routing map linkage fix so stale effect-context destruction preserves active FSR FG status); 2026-09-14 (Smooth Motion status now comes from the present interposer's output cadence, not from command-list work populations or paired Present gaps; the 2026-07-29 heuristics survive only as the DX11/Vulkan fallback. PID-scoped Vulkan/DLSS FG publication and shared ABI 53 unchanged.)

### Stale FFX effect context destruction preserving active FSR FG (2026-12-20, fixed, HW retest pending)

- Session `20261220_201446` (0.1.7777, Talos DX12, DLSS ↔ FSR ↔ XeFG switching): on the second FSR FG activation (`20:19:54.547`), the game created and enabled a replacement FSR FG effect context (`00000194474C0000`), then 454 ms later (`20:19:55.001`) lazily destroyed the retired effect context from the first activation (`0000019385AB0000`).
- **Root cause:** `FrameGenerationRoutingState` in `hook/ffx/ffx_hook_internal.h` was wrapped in an unnamed `namespace { ... }`, giving `inline std::unordered_map<ffxContext, FrameGenerationRoutingState> ffx_hook_g_FrameGenerationRoutingByContext` **internal linkage** per TU (`ffx_hook_context.cpp`, `ffx_hook_context_destroy.cpp`, and `ffx_hook_api.cpp` each got a separate map). `Hooked_ffxDestroyContext` therefore always saw an empty map (`otherEnabledEffect=false`), cleared direct FFX API confirmation and turned FSR FG OFF globally, while `Hooked_ffxConfigure` kept logging `configure unchanged` on its own TU-local map for the next 14 s.
- **Fix:** renamed to external-linkage `struct FfxFrameGenerationRoutingState` in `hook/ffx/ffx_hook_internal.h`, added self-healing re-latch in `Hooked_ffxConfigure(enabled=1)` if global FFX confirmation is absent, and logged stale effect-context destruction in `hook/ffx/ffx_hook_context_destroy.cpp`.
- **Invariant:** never put a type referenced by an `inline` header variable inside an anonymous namespace.
- **Test:** FG flow scenario `FlowFSR.DestroyingStaleEffectContextPreservesActiveFSRFGStatus` (`tests/flow/test_flow_fsr.cpp`).

Primary sources:
- `hook/present/present_interposer_cadence.h`
- `hook/present/present_interposer_tracking.cpp`
- `hook/overlay/overlay_metrics_publisher.cpp`
- `hook/overlay/overlay_metrics_planner_publisher.cpp`
- `hook/overlay/overlay_fg_metric_policy.h`
- `hook/d3d12/dx12_overlay_policy.h`
- `hook/d3d11/dx11_hook.cpp`
- `hook/vulkan_layer/layer_overlay.cpp`
- `build.py`
- `hook/streamline/streamline_runtime_policy.h`
- `hook/streamline/{streamline_hook,streamline_hook_state}.cpp`
- `common/shared_defs_detail/{capture_state,shared_memory_layout}.h`
- `tests/test_shared_runtime_state.cpp`
- `tests/test_overlay_fg_status_publication.cpp`
- `tests/test_present_interposer_cadence.cpp`
- `tests/{test_streamline_runtime_policy,test_streamline_runtime_policy_part2}.cpp`

## Scope
This page records how the current tree publishes visible FG status to the overlay.

## Facts
- The current shared helper for FG publication is `PublishOverlayFGMetrics()`.
- `PublishDetectedOverlayFGMetrics()` is the direct-render-path adapter: it snapshots the existing detector's active
  state, runtime mode, output/base FPS, and multiplier, then delegates to the same canonical publisher. It does not
  alter detection or runtime priority.

### NGX feature identity: Neural Rendering is not frame generation

- Last verified: 2026-10-28 against `nvngx_hook_feature.cpp`, `nvngx_hook_lifecycle.cpp`,
  `ngx_fg_observation.cpp`, and the Metro 2033 Redux portion of session `20261028_131959`.
- `hook/ngx/ngx_feature_lifecycle.h:IsFrameGenerationFeature` owns the shared creation/evaluation
  classification. Feature 11 is FG in [NVIDIA's public enum](https://github.com/NVIDIA/DLSS/blob/main/include/nvsdk_ngx_defs.h);
  feature 9 remains accepted for existing FG integrations. Multi-frame generation uses an FG feature with
  `DLSSG.MultiFrameCount`, not a separate feature 18. The public enum still labels 18 reserved; the session's
  vendor log identifies the corresponding create as DLSSNR in `nvngx_dlssnr`, with SR feature 1 alongside it.
- Previously CE accepted 18 as MFG even without a multiplier parameter and defaulted it to 2x. The session
  published `fg=1 multiplier=2 baseFps=69.7 outputFps=139.3` despite every observed Present being application
  traffic and Streamline FG remaining off. Latency then modelled a 14.3 ms application interval and an extra
  generator hold for an actual ~7.2 ms application cadence. Fixing classification removes those invented terms;
  it does not establish that the separate measured present-to-display delay is accurate.
- Creation logs `NVNGX: DLSS Neural Rendering feature 18 created` once through `ChangeGate`. NR evaluation
  does not inspect/enforce FG factors, publish FG activity, or displace SR/RR publication. SR and NR can coexist.
- Regression: `NgxFeatureLifecycleTest.NeuralRenderingAndUpscalingAreNotFrameGeneration` and
  `FlowNGX.NeuralRenderingDoesNotActivateFrameGeneration` (real hooked create/evaluate/release with SR active
  and an NR parameter block carrying a misleading FG count). Positive flow cases retain both FG identities,
  live 3x/4x factors, accepted-OFF precedence and the late-injection factor latch.

### NVIDIA Smooth Motion: the output cadence is the evidence
- `NvPresent64` is a present interposer, not an in-process FG runtime: it hands the application a proxy swapchain
  and keeps a private real DXGI chain, on its own command queue, for the interpolated output. See
  `dx12-overlay-third-party-coexistence.md` for the topology and the device-removal it caused.
- **The application's present stream is 1x by construction under Smooth Motion.** Every heuristic below - the
  two-work-population test and the paired-gap test - reads whatever stream `RecordFrame()` is fed, and it is fed
  from `DX12_ProcessFrame`. Those heuristics only ever reported 2x while CE was processing NvPresent64's PRIVATE
  output chain, which is exactly what removed the D3D12 device in session `20260914_102700`. Do not "restore" them
  by putting CE back on that chain.
- The authoritative signal is the interposer's output presents against the application's frames, which come from the
  application's own presents where CE has them and otherwise from the runs on NvPresent's workers: all of a frame's
  outputs come from one thread. `present-interposers.md` has the evidence, the windows and the status latch.
  Session `20260914_105853` measures exactly two private-chain presents per application present.
- 1:1 forwarding means Smooth Motion is loaded and NOT engaged. It must publish as no frame generation, never as a
  1x generator.
- The FG row's output rate is what reaches the screen (the display stream), and its base rate is the measured
  application rate, never above that. Neither comes from `cachedOutputFPS`.
- The 2026-07-29 command-work and paired-gap heuristics remain only until a window has decided, for an interposer whose
  frames cannot be told apart at all. The cadence cannot override an active in-process FG runtime:
  DLSS-G and FFX own the swapchain themselves and their presents are not an interposer's output chain.
- Forced vsync IS reachable under Smooth Motion, but only on the interposer's own output flip - never above it.
  See `present-interposers.md`.

- NvPresent module detection disables the FG detector's default dormant mode. This is necessary because Smooth
  Motion has no DLSS/FFX API activation to wake pattern analysis, and its active state requires the existing
  confirmed 2x frame pattern rather than module presence alone. Strange Brigade DX12 session `20260729_182021`
  exposed the old contradiction by logging NvPresent followed by dormant pattern suppression and permanent
  `runtime=Off`.
- Strange Brigade rerun `20260729_183342` showed that NvPresent-generated DX12 frames are low-work rather than
  necessarily zero-work: steady sampling reported 56 total frames, 31 high-work frames, 130 output FPS, and 72
  high-work/base FPS, while individual generated Presents still had two command lists. NvPresent-specific 2x
  inference therefore accepts only a substantial two-population window near 2x (minimum 30 total and ten frames in
  each population, ratio 1.6x-2.4x) before the existing multi-sample confirmation can activate the label.
- Third run `20260729_184536`, with driver-forced VSync and a ULL cap near 138 FPS, showed why command-work
  populations are only one evidence source. A steady 120-Present window contained 31 high-work samples and looked
  like about 4x through CE's queue classifier, although Smooth Motion itself remained 2x. The raw Present callbacks
  instead alternated between short and long gaps (typically about 0.6/13.8 ms; 96% contrasting in the steady
  region), consistent with NvPresent pacing generated output below the callback/flip-metering boundary.
- Paired-callback evidence is relative rather than tied to 138 FPS: after at least 20 gaps, 80% of adjacent gaps must
  contrast by at least 3x. It misses pairs the driver spreads further (10000/3900 us in `20261106_171629` reads 2:1), so
  it only speaks while no window has decided. Direct DX11 and Vulkan paths feed the same
  history; DX12 also retains its independent two-work-population proof. Confirmation requires three qualifying
  evaluations, which need not be adjacent. Active Streamline/DLSS/FSR evidence or explicit FG cleanup still clears the
  status immediately.
- Smooth Motion pattern evaluation is blocked by active Streamline/DLSS/FSR evidence, but not by an idle Streamline
  module.
- Direct DX11 processing invokes that adapter before `ProcessDX11FrameWithOverlayOrdering()`. This covers the
  DX11-owned Present/wrapper paths even when the outer shared DXGI publisher is not the active route.
- Vulkan invokes the same adapter immediately after updating its `PerformanceMetrics` and before recording/waiting
  for the overlay draw. The Vulkan layer explicitly links the generic publisher object; it does not link the
  DX12 planner-specific publisher.
- DX12 retains its existing transition-aware direct/planner publication paths. Splitting the planner overload into
  `overlay_metrics_planner_publisher.cpp` does not change its preferred-state sequence or stale-plan arbitration.
- Visible type resolution now lives in `overlay_fg_metric_policy.h`. DX12's compatibility entrypoints delegate to
  that API-neutral mapping, so DX11, DX12, and Vulkan publish the same `DLSS FG`, `FSR FG`, `NVIDIA SM`, and inactive
  metric types.
- The main DXGI/DX12 publication call sites still route through the planner-aware `PublishOverlayFGMetrics(..., FGActionPlan, ...)` helper rather than each caller independently deciding `(effectiveFGActive, runtimeMode)` ad hoc.
- That planner-aware helper now first asks DX12 for the latest preferred visible FG state. This lets the shared publisher keep using a common entrypoint while avoiding stale planner repaints when DX12 already computed a newer user-visible state.
- The preferred visible-state cache and the planner now share one publication-order sequence. When they disagree, the publisher lets the newer state win instead of unconditionally trusting the preferred cache. This preserves the old stale-plan fix while allowing a later planner `off` update to beat an older cached `DLSS FG` / `FSR FG` label during menu churn or shutdown-adjacent sequences.
- `DX12::ProcessFrame` still computes the most authoritative per-frame visible FG state (`currentFGActive`, `currentRuntimeMode`) and publishes it directly. It now also seeds the shared preferred-publication cache so later planner-based refreshes cannot repaint an older label after `ProcessFrame` already corrected it.
- `DX12_OnStreamlineFGStateChanged` and `DX12_RenderOverlayViaFFXPresentCallback` also seed that preferred-publication cache, so immediate transition/callback publications can reflect the latest visible state even before the next `ProcessFrame`.
- When the planner disagrees with DX12's preferred visible state, the shared helper now emits `FG publication preferred override: ... winner=... planner_sequence=... preferred_sequence=...` so future stale-label traces show exactly which refresh path tried to repaint an older state and which side was newer.
- That helper uses `ResolveOverlayFGMetricType()` to map `(effectiveFGActive, runtimeMode)` into the published FG type.
- If frame generation is active but the resolved published type is `0`, the helper logs an invariant violation.
- When FG is active, the helper currently publishes a multiplier of at least `2`.
- A configured `dlss_fg_factor` (2x..6x) is the factor CE forwards to Streamline/NGX and is now also the factor the
  Streamline viewport aggregator publishes as soon as the runtime signals that viewport active. A known
  `numFramesToGenerateMax` still clamps it. Gothic Remake session `20260831_223114` otherwise displayed the runtime's
  transient default `DLSS FG 2x` until the main-menu NGX feature creation finally exposed the configured 4x factor.
  Visible factor publication and limiter production qualification are intentionally separate: the overlay can show
  the configured 4x intent while the limiter reports `fgProof=pending` and stays on an unscaled cadence until native
  execution begins.
- When FG is inactive, the helper resets published output FPS and base FPS to `0.0f` and resets the multiplier to `1`.
- The helper tracks the last published state and only emits the main publication log when the visible state actually changes.
- A stale visible FG label can still originate upstream from runtime classification drift even when `PublishOverlayFGMetrics()` itself behaves correctly. Talos `installed/captureengine/logs/20260416_192846` showed this explicitly: CE first published `runtime=STREAMLINE_NO_FG active=0`, then immediately re-detected heuristic `FSR_FG` from a lingering runtime-owned queue after `ffxConfigure(frameGenerationEnabled=0)` had already disabled the native FSR present-callback bridge.
- GTA `installed/captureengine/logs/20260715_141520` showed another upstream ownership failure: after repeated stable DLSS-G menu suspend/resume cycles, the generic startup stale-OFF proof latch suppressed a real inactive GetState plus every matching SetOptions OFF. Streamline reported `REFLEX-NOT-DETECTED` while CE kept DLSS-G logically ON, so status and routing could not mirror the runtime. Supplied post-FSR session `20260717_235919` proved the same mismatch can begin immediately after the first confirmed PostSL render while CE is still settling. A game-input Reflex deactivation now arms a one-shot authoritative OFF after that first confirmation; the next active-to-inactive runtime edge consumes it even during startup bookkeeping, while pre-confirmation Reflex churn remains protected. This decision uses the incoming game signal, not CE's optional forwarded manual-limiter interval.
- The current tree now treats an explicit native-FSR `frameGenerationEnabled=0` signal as authoritative during runtime-owned teardown: heuristic `FSR_FG` reactivation is suppressed until the runtime-owned swapchain ownership actually unwinds or native FSR explicitly turns back on. That keeps the visible overlay status from snapping back to stale `FSR FG` after a real `FSR_FG -> off` transition.
- Talos `installed/captureengine/logs/20260423_215138` and the immediate build-`0.1.2565` rerun `installed/captureengine/logs/20260423_220858` showed a different upstream family: publication freshness was already correct, but CE missed the final authoritative `DLSS FG -> off` edge entirely because `slDLSSGSetOptions` inline hooking failed in that session and the first fallback only covered the core Streamline DLLs, not the later owner module backing the actual feature export.
- The current tree now keeps the key Streamline FG exports reachable through four interception seams: inline hook on the export itself, wrapper substitution through `slGetFeatureFunction`, dynamic lookup hooks for direct `GetProcAddress` requests, and an owner-module direct-import fallback armed from the real returned feature-export pointer when export-inline patching fails. That means an explicit menu-side OFF can still clear the visible overlay state immediately even if the export-inline hook failed in that process.
- Talos `installed/captureengine/logs/20260425_002642` showed why the owner-module fallback also has to be discovered from loaded feature DLLs, not only from a later intercepted feature lookup: `slDLSSGSetOptions` inline patching failed, `slDLSSGGetState` stayed active in the 2D menu, and no explicit OFF reached CE while the game setting was already off. `hook/streamline/streamline_hook.cpp` now scans all loaded `sl.*.dll` modules, including feature owners such as `sl.dlss_g.dll`, and retries direct-import fallbacks on later module scans. `hook/hooking/iat_hook.cpp` now no-ops already-patched import slots so these retries are idempotent and cannot corrupt the saved original function pointer.
- Talos `installed/captureengine/logs/20260425_173428` showed a different stale-visible-state route during `FSR FG -> DLSS FG` in the 2D menu: CE did publish DLSS FG internally from `slDLSSGGetState`, but the overlay disappeared because PostSL stayed pending with `safeBootstrap=0`. The current DX12 policy now considers the fresh runtime-owned Streamline swapchain queue safe when it is also the live command queue and CE has a tracked ECL submit path for that queue. Fresh authoritative Streamline handoffs also become pending immediately, so the queue-change heuristic cannot briefly repaint the handoff as `FSR_FG` before DLSS FG wins.
- Talos `installed/captureengine/logs/20260425_181251` showed no final authoritative OFF evidence after a menu-side `DLSS FG -> all FG off` request: Streamline `GetState` remained active and PostSL kept submitting, so publication correctly retained the last known DLSS FG runtime state. The current diagnostics now log fresh `sl.*.dll` load inspection, `slGetFeatureFunction` lookup outcomes, returned-wrapper fallback use, proactive hook gaps, and sampled `slDLSSGGetState` options/state so the next repro can distinguish a missed hook seam from the game simply delaying the real Streamline OFF call until 3D rendering resumes.
- Talos `installed/captureengine/logs/20260425_191325` proved the next upstream stale-label seam: after a captured `slDLSSGSetOptions(ON)` on viewport `1`, the later menu-side off surfaced as an authoritative `slDLSSGGetState(optionsMode=off)` with capability and fence evidence on viewport `0`, not as another captured `SetOptions(OFF)`. The Streamline viewport aggregator now clears all cached DLSSG viewport runtime states on successful non-suppressed `SetOptions(OFF)` and on evidence-backed disabled `GetState` readbacks, so a stale active sibling viewport cannot keep the visible overlay label on `DLSS FG` in a 2D menu.
- **The Vulkan layer is a separate DLL, so its FG detector is not the hook DLL's.** `g_FGCompat` in
  `VK_LAYER_CE_overlay` is mirrored from `SharedMemory::dlssState::fgPublication` on the present path,
  and `PublishDetectedOverlayFGMetrics` snapshots that mirror. Until 2026-08-31 the mirror sat inside the FPS
  limiter's `if (!asyncPresentDetected)` block in `Capture_vkQueuePresentKHR`, which is dead for the rest of the
  session once that latch trips. Portal RTX session `20260831_054801`: the latch tripped 7.5 s in
  (`Async present detected ... submit=4624 present=30768`), the user changed DLSS FG from 4x to 3x in the game's
  menu at 05:49:03, `hook_debug.log` recorded `NVNGX FG: live EvaluateFeature parameters report 3x output
  (DLSSG.MultiFrameCount=2)` and `FG: DLSS FG multiplier 4 -> 3`, and `vulkan_layer.log` never moved past its startup
  `FG: DLSS FG multiplier 0 -> 4`. The overlay showed the factor the game was started with for the whole run. The
  mirror now runs on every present, independently of limiter state.
- Shared ABI 53 makes that hook-to-layer publication one coherent 64-bit value containing publisher PID, active
  state, and multiplier. The layer accepts it only from its own exact renderer/client claim. Session
  `20260901_174634` proved why both identities are required: Portal RTX's child renderer left DLSS FG 3x published;
  Filter Tester then mirrored that stale value and displayed DLSS FG despite having no DLSS runtime. The same stale
  session also left Vulkan ownership set, causing a later Talos DX12 process that merely loaded `vulkan-1.dll` to
  bypass every DXGI/D3D hook. Vulkan ownership, recent-present evidence, present-thread evidence, and overlay-active
  evidence are now PID-tagged publications scoped to the renderer/client process tree. An unrelated process rejects
  them even if the old publisher is still alive or never ran shutdown; owner-only compare-exchange teardown prevents
  an older layer from clearing a newer target. The sensor loop still reaps provably dead claims as hygiene.
- The NGX side of that path is `ProcessEvaluateFeature`: every successful frame-generation `EvaluateFeature` writes
  the observed factor to both `g_FGCompat` and the coherent PID-tagged publication, so an in-game MFG change is
  authoritative at the next evaluation. `DLSSG.MultiFrameCount` counts *generated* frames, so the visible factor is
  that value plus one.
- Current tests explicitly require:
  - `FSR FG` to publish as `FSR FG`
  - `DLSS FG` to publish as `DLSS FG`
  - NVIDIA Smooth Motion to publish as `NVIDIA SM`
  - switching between those modes to update the visible label immediately
  - transitioning back to `off` to clear the published FG status back to the baseline `FG` label
  - NvPresent detection to wake pattern analysis without claiming Smooth Motion from module presence alone
  - Streamline module presence without confirmed FG to remain `STREAMLINE_NO_FG` after NvPresent detection
  - the observed 56-total/31-high-work NvPresent window to infer 2x while startup-skewed, all-high-work,
    insufficient-minority, module-absent, and 3x-shaped windows remain rejected
  - the observed short/long Present pairing to infer 2x independently of absolute FPS, while uniform/insufficient/
    sparse-contrast and module-absent windows remain rejected
  - confirmed Smooth Motion to stay latched across pacing/cap changes but clear immediately for competing FG evidence
  - idle Streamline support to permit Smooth Motion confirmation while active Streamline/DLSS/FSR evidence blocks it
  - a Portal renderer/client publication to be invisible to later Filter Tester and Talos process identities
- Source-contract coverage requires both the direct DX11 and Vulkan render paths to publish detected status before
  overlay rendering, and requires the Vulkan layer build to link the generic publisher implementation.
- `tests/test_overlay_fg_status_publication.cpp` now also covers the planner-driven publication overload directly, including both directions of the freshness rule: a stale planner `DLSS FG` publication overridden by the latest DX12-visible `FSR FG` / `off` state, and a newer planner `off` update beating an older cached preferred `DLSS FG` state.
- Build `0.1.5250` passed the complete clean verification gate, including x64/x86 hook and Vulkan-layer builds, the
  full native suite, all Python tool self-tests, lint/ratchets, and x64 ASan/UBSan.

### Intel XeSS frame generation: type 4, measured from its own presents (2026-10-23, flow only)
- `FGMetricType::kXeFG = 4`, label `XeFG`, `RuntimeMode::kXeFG`: XeFG's native swapchain is registered as
  runtime-presented (`ce::fg_presenter`) and `xefgSwapChainSetEnabled(1)`. The factor is the measured cadence
  (outputs per `Present` on XeFG's chain against application frames per `xefgSwapChainSetPresentId`), the
  configured `SetNumInterpolatedFrames + 1` only until one is measured (divergence logged on change).
- Native NVAPI/Streamline latency reports are ignored for type 4 as for FSR FG (type 2).
- Under OptiScaler `FGInput=DLSSG` the game's DLSS-G API is OptiScaler's: that Streamline signal is a front and
  never publishes DLSS FG (`frame-generation/xefg.md`, invariant 5).

## Practical Guidance
- Route visible FG status publication through the shared helper instead of duplicating mapping logic in multiple runtime paths.
- Treat the visible overlay state as user-facing correctness, not cosmetic best effort.
- When changing FG routing or detection, verify that label, multiplier, base FPS, and output FPS all move together instead of leaving a stale mixed state on screen.
- When a visible label is stale but `PublishOverlayFGMetrics()` is publishing the wrong runtime, fix the upstream runtime-state ownership/heuristic boundary instead of papering over the label mapping.
- When a visible label is stale and the log never shows the final authoritative OFF edge, inspect Streamline feature-hook coverage first (`slDLSSGSetOptions`, `slDLSSGGetState`, current `slReflexSetOptions`, and legacy `slReflexSetConstants`) before revisiting publication-order logic, and verify that the fallback was armed on the actual owner module of the failing export rather than only on `sl.interposer.dll` / `sl.common.dll`.
- If a menu-side DLSS FG disable is not visible until leaving a 2D menu, first decide whether the log contains an authoritative disable edge. A successful non-suppressed `slDLSSGSetOptions(OFF)` is authoritative. A disabled `slDLSSGGetState` with options, known capability, and fence evidence is also authoritative enough to clear stale cached Streamline viewport state. A steady active `slDLSSGGetState` in menu rendering is not enough to clear the label by itself.
- After the current DLSS-G epoch has produced its first confirmed PostSL render, a game-input Reflex ON-to-OFF edge followed by an inactive GetState/SetOptions edge is authoritative suspend evidence and must not be reclassified as cold-start churn merely because CE is still settling/stabilizing. A Reflex bounce before PostSL confirmation remains non-authoritative. Keep CE's configured manual Reflex interval separate from this game-state decision.
- For this family, first check for `Streamline Hook: slGetFeatureFunction returned slDLSSGSetOptions`, `Using returned-pointer wrapper fallback`, `slDLSSGSetOptions forwarded/suppressed requested=off`, sampled `slDLSSGGetState observed ... optionsMode=off/on clearAll=...`, and `Cleared ... cached DLSSG viewport runtime state(s)` lines before changing publication logic.
- If a menu-side `FSR FG -> DLSS FG` switch detects DLSS FG but the overlay disappears, inspect the post-FSR bootstrap proof rather than only the label publisher. A fresh runtime-owned Streamline swapchain queue with a tracked submit path and matching live command queue is now valid bootstrap evidence; `safeBootstrap=0` in that shape is stale.
- Inactive `Off` and inactive `STREAMLINE_NO_FG` both publish FG metric type `0`; do not treat that label-level equivalence as an overlay divergence. Use `DoOverlayFGPublishedTypesDiffer(...)` when deciding whether planner-vs-visible publication differences deserve override diagnostics.
- If a runtime path can produce stale status for even a few frames, add a regression test before assuming the behavior is acceptable.

## Open Questions / Stale-Risk
- **One owner for the DLSS FG factor (2026-12-21):** `FGCompatibility` weighs it, strongest first: runtime evaluation (`NoteDLSSFGRuntimeMultiplier`, NGX `EvaluateFeature`), request (`slDLSSGSetOptions`), feature creation (`CreateFeature`). Creation only seeds the factor when no request, measurement, or evaluation is known yet (late injection or unhooked Streamline), because Streamline reuses NGX parameter blocks across activations (`20261221_140328`: a fresh `2x` request flipped to stale `4x` for ~147 ms at `CreateFeature` before the first evaluation). Ignored conflicting creation values log through `ChangeGate`. Once an evaluation was seen, no measurement replaces it until DLSS FG turns off. Metrics, latency, limiter and capture read the owner's result and never prefer a measurement of their own. `Tracker::ProvenGeneratorFactor` (`hook/metrics/system_latency_metrics.h`) is evidence only; the rule is `GeneratorFactorMeasurement` (`hook/metrics/generator_factor_measurement.h`): 64 source frames of the same reading, own flips only, started over by composed output, a display gap, a changed request or 1x output (else the readings around many menus add up); `NoteDLSSFGMeasuredMultiplier` refuses it when evaluations are known.
  - Why: a 32-output window mixes single and generated frames while FG turns on or off, so 4x read 2x and 6x read 2x/3x, and with the measurement and the evaluation both writing, the factor flipped 512 times in 7 s (`20261220_154614`, 4x; `20261220_214808`, 6x read 2x-5x). Builds up to 0.1.7744 changed it once per activation. Each flip also restarts the limiter's pacing.
  - `dargo8` has no `NVNGX FG` line at all, so evaluation precedence does not affect the wrapper case. Its 3x reading drops into the dead zone now and then; readings that fit no factor therefore do not restart the proof.
  - The Vulkan layer mirrors the hook DLL's factor as an evaluation: the hook has weighed it already.
  - Known limit: without evaluations, generated frames that are steadily dropped outside composition can still prove a lower factor. Refusing measurements near the refresh rate would refuse Horizon (240 fps at 240 Hz).
  - Check: `FG: DLSS FG multiplier A -> B (..., source=request|creation|evaluation|measured)`. Tests: `test_dlss_factor_transitions.cpp`. Hardware run pending.
- **Repeated FSR enable (2026-12-21):** `ShouldRestoreFSRFGFromRepeatedEnable` restores a lost FSR state from an unchanged `ffxConfigure(enabled=1)` only while DLSS FG is off. DLSS FG clears that state on purpose, and a late configure of the departing context took presentation back (found by reading; no session shows it).
- **Tag-derived DLSS-G cadence & multiplier (2026-12-20, `dargo6` -> validated in `dargo8`):** HFW (SL 2.2.1) + OptiScaler (`WINHTTP.dll`, co-resident SL 2.14.16) requested `numFramesToGenerate=1` (2x) while producing 3x (80 base -> 240 output). `ApplicationTagCadence` (`hook/metrics/application_tag_cadence.h`) + `ResolveMeasuredFGMultiplier` fixed this (`dargo8` published `multiplier=3 baseFps=75.3 outputFps=227.2`). `dargo8` also showed `sl.pcl.dll` was probed and immediately unloaded before `sl.reflex.dll`, leaving `TryResolvePCLFeatureHook` completely gated out; `IsPclFeatureQueryEligible` now keeps PCL queries eligible whenever `sl.pcl.dll`, `sl.reflex.dll`, or Reflex hooks are active, and `NvAPI_D3D_GetLatency` falls back to Streamline's accepted D3D12 device with `ChangeGate` probe logging. Live HFW + OptiScaler PC Latency retest pending.
- Stale risk is medium because publication correctness still depends on runtime classification and call ordering
  across the API paths. The direct DX11/Vulkan bridge and NvPresent dormant-mode wakeup are offline-tested; a fresh
  Strange Brigade x64 DX12 rerun plus native DX11 and Vulkan Smooth Motion validation remain required.
- Re-check this page after any change to `ResolveFGMetricType()`, `PublishOverlayFGMetrics()`,
  `PublishDetectedOverlayFGMetrics()`, the Vulkan layer source list, or DX12 overlay routing that publishes FG state.
