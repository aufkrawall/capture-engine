# llm-wiki Log — Archive 2026-W47a

### 2026-11-22 - AMD AMF option compatibility fixes, codec-open trace capture, template curation

- Audited `mediaengine/video/video_encoder_backend_options.cpp` against bundled FFmpeg `amfenc_{h264,hevc,av1}.c` and
  AMF 1.5.2 docs/samples (`AMF_Video_Encode*_API.md`, `AMF_Video_PreAnalysis_API.md`, `DisplayDvrPipeline.cpp`):
  - **Planner fixes (`bb3cec2a`):** made `[AMF] preanalysis` tri-state (`auto|disabled|enabled`, default `auto`) so
    `CQ`/`QVBR`/`HQVBR`/`HQCBR` enable PreAnalysis automatically instead of forcing `preanalysis=0`; prevented
    simultaneous encoder-side (`vbaq`/`aq_mode`, `high_motion_quality_boost_enable`) and PA AQ/boost flags; always
    emitted `pa_lookahead_buffer_depth` (raising `0 -> 1` for TAQ/PA boost, using DX11 gaming `pa_taq_mode=2`, and
    raising `async_depth > lookahead`) so AMF's 11-frame default cannot deadlock a smaller `async_depth`; guarded CQP
    (incl. `av1_amf` `aq_mode`), non-CBR `filler_data`, low-latency `preencode`, 10-bit P010 PreAnalysis (fail closed
    on PA-dependent RCs, clean degradation for optional PA assists), and `1..51` QVBR / `1..255` AV1 CQP bounds.
  - **Open-failure trace diagnostics (`9aecb93c`):** `hwcontext_amf.c` logs `AMF_TRACE_WARNING`/`ERROR` through
    `av_log(..., AV_LOG_DEBUG, ...)`, which `CaptureEngineAvLogCallback` previously dropped at `AV_LOG_INFO`. Added
    `ScopedAvOpenDebugCapture` (`mediaengine/engine/av_log_open_capture.{h,cpp}`) to retain a bounded, redacted tail
    during `avcodec_open2` and flush it only on failure (zero noise on success; tail line also in `encoder_auto_probe`).
  - **Template & hardware probe:** commented out advanced/streaming-only `[AMF]` keys in `config.ini.template` while
    keeping full parser compatibility, and added `tests/test_amf_matrix_probe.cpp` (always-run FFmpeg `av_opt_set`
    matrix check + opt-in `DISABLED_PrintHardwareCompatibilityMatrix` for real Radeon hardware). Live AMD hardware
    validation remains pending (no Radeon GPU on dev host).

### 2026-11-21 - ReLimiter 4.0 / ReShade add-on coexistence (5 root causes fixed)

- User report: with Capture Engine injected alongside ReLimiter 4.0 (`relimiter.addon64`), ReLimiter disabled frame
  pacing due to "unknown FG source" and its performance overlay stopped working. Source audit of ReLimiter v4.0.0
  against CE identified five generic hook-coexistence bugs (fixed across 4 commits: `070ae4c8`, `2371b142`,
  `e987ab5`, `922667a0`):
  1. **DACL-protected peer threads** (`070ae4c8`): ReLimiter's permanent hook-installer thread denies
     `THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT` (`0x1A`) to `WinWorldSid`, causing CE's
     Toolhelp thread walk (`WalkCurrentProcessThreadsViaSystemSnapshot`) to abort with `ERROR_ACCESS_DENIED` ->
     `QuiesceFailure::kEnumeration`. Both `NtGetNextThread` and Toolhelp walks now fall back to
     query-only handles (`ThreadAccessVisitor`) and `ThreadQuiescence` skips DACL-protected peers (kept open across
     passes so snapshots stay stable, logged post-resume) while still failing closed on normal `SuspendThread` errors.
     Verified with a real-kernel DACL test on both `NtGetNextThread` and forced Toolhelp paths (`test_thread_quiescence.cpp`).
  2. **ReShade add-on IAT/GetProcAddress & NVAPI flip-metering exclusion** (`2371b142`): `.addon64`/`.addon32`/`.addon`
     modules were missing from `IsThirdPartyOverlayModulePath` (`module_table.h`), so CE patched `relimiter.addon64`'s
     IAT (`GetProcAddress` -> `DetourGetProcAddress`) and `flip_metering_bridge::MaybeAnswerQueryInterface` handed it
     `Observed_SetFlipConfig` instead of `nvapi64.dll`'s real `NvAPI_D3D12_SetFlipConfig` (breaking `FlipMeteringFlowing`).
     ReShade add-ons are now excluded from IAT/GetProcAddress interception (without inflating tracked-overlay counts),
     and third-party overlay/add-on callers receive native `NvAPI_D3D12_SetFlipConfig` unwrapped.
  3. **Streamline feature-function wrapper substitution** (`e987ab5`): `Hooked_slGetFeatureFunction` unconditionally
     replaced `*outPtr` for `slDLSSGSetOptions`/`slDLSSGGetState` even when CE's direct inline hook on `sl.dlss_g.dll`
     succeeded — breaking ReLimiter's `StreamlineQueue_SetFeatureModule` range discovery (`capture_hook_x64.dll` instead
     of `sl.dlss_g.dll`) and letting games bypass ReLimiter's MinHook entry hooks. Wrapper substitution now runs only
     when the inline hook is unavailable, and never for third-party overlay/add-on callers.
  4. **Native D3D12 command queue vtable patching** (`922667a0`): CE patched `ID3D12CommandQueue` vtable slots `[10]`
     (`ExecuteCommandLists`) and `[14]` (`Signal`) in place, breaking ReLimiter's `RuntimeMethods`/`MatchesQueue`/
     `IsD3D12Method` checks that require those slots to stay inside `D3D12Core.dll`/`d3d12.dll`. Native D3D12 queue
     methods are now intercepted via `InlineHook::InstallPublished` (leaving vtable slots untouched in `D3D12Core.dll`),
     separating native identity from callable inline trampolines; non-native/proxy queues keep `VTableHook::Create`.
     Verified with unit tests (`Dx12QueueDispatchPolicyTest`) and headless WARP flow test
     `FlowQueueDispatch.NativeD3D12QueueKeepsVTableSlotsInD3D12Core`. Live in-game ReLimiter 4.0 hardware retest pending.

### 2026-11-20 - Reliable overlay GPU load: NVML PMU + D3DKMT node statistics + stabilizer (implemented)

- `MirrorsEdge.exe` (x86 native DX9, `megpuload`, PID 28952, `0.1.7535`, RTX 5070 with HAGS `HwSchMode=2`): while
  rendering steadily at 948–1008 FPS (`perf_metrics_28952.csv`, `hook_debug.log`), overlay GPU load jumped
  `26% -> 0% -> 0% -> 0% -> 100%` because `host_metrics.cpp` published raw, unfiltered 1 s PDH
  `\GPU Engine(*)\Utilization Percentage` polls. WDDM/HAGS per-process `RunningTime` both drops to 0%/100% bursts
  on high-FPS DX9 and inflates toward ~100% under FIFO V-Sync when queued frames wait on scanout fences (whereas a
  CPU FPS limiter drains the queue).
- Live RTX 5070 probes (`nvml.dll` + `D3DKMTQueryAdapterInfo`/`D3DKMTQueryStatistics`):
  - `D3DKMTQueryAdapterInfo(KMTQAITYPE_ADAPTERADDRESS=6)` matches `nvmlDeviceGetPciInfo_v3` (`bus=6 dev=0 fn=0`;
    software WARP returns `0xFFFFFFFF`), enabling exact multi-GPU LUID-to-NVML matching.
  - `nvmlDeviceGetSamples(NVML_GPU_UTILIZATION_SAMPLES=1)` provides 200 ms hardware PMU GR-engine samples
    (excluding NVENC/NVDEC), reading steady `22–23%`, `62–63%`, `93–94%` on DX9 and `3–8%` on light/moderate FIFO
    V-Sync with ~200–400 ms step response.
  - `KMTQAITYPE_NODEMETADATA=25` uses `#pragma pack(1)` (`sizeof == 78`) and classifies all 14 RTX 5070 nodes
    (3D, Copy, VideoEncode, VideoDecode, OFA, JPEG), allowing direct adapter-wide `D3DKMTQueryStatistics(NODE)`
    running-time deltas for non-NVIDIA GPUs without PDH wildcard/per-process churn.
- Implemented `captureengine/app/gpu_load_policy.h` (`IntegrateNvmlGpuSamples`, `IsD3dkmtVideoEngineNode`,
  `ComputeD3dkmtAdapterLoadPercent`, `EvaluatePdhGpuLoadPoll`, `GpuLoadStabilizer`) and `gpu_load_sampler.{h,cpp}`,
  wired into `host_metrics.cpp` (NVML -> D3DKMT -> hardened PDH) and `sensor_service.cpp` (500 ms active-target
  polling, `[Metrics] GPU load source:` transition log, `gpuSrc`/`gpuHeld`/`gpuDrop` in `[Sensors] Summary`).
- Tests: `tests/test_gpu_load_sampler.cpp` (13 tests) + `HostMetricsSourceInvariantTest.HostMetricsUsesLayeredGpuLoadSamplerAndStabilizer`.
  In-game Mirror's Edge and FIFO V-Sync hardware retest pending.
