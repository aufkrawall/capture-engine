# Overlay Host Telemetry and Hardware Sensors

Split out of `overlay-rendering.md` on 2026-12-29; the text keeps the dates of its own checks. What draws the
values, and the hardware validation still owed, is there.

Primary sources:
- `captureengine/app/host_metrics.{h,cpp}`
- `captureengine/app/host_metrics_policy.h`
- `captureengine/sensors/sensor_service.cpp`
- `captureengine/sensors/native_sensors.{h,cpp}`, `nvapi_sensors.{h,cpp}`
- `captureengine/sensors/sensor_plugin.{h,cpp}`
- `captureengine/sensors/sensor_snapshot_cache.h`, `sensor_snapshot_diagnostics.h`
- `captureengine/sensors/sensor_bridge_host.{h,cpp}`
- `captureengine/sensors/sensor_bridge_lhm.{h,cpp}`
- `captureengine/sensors/sensor_selection_policy.h`, `gpu_hotspot.{h,cpp}`, `gpu_hotspot_system.cpp`
- `captureengine/sensors/pawnio_setup.{h,cpp}`
- `tools/build/build_lhm_plugin.py`
- `captureengine/sensors/clr_interop.{h,cpp}`
- `tools/licenses/LibreHardwareMonitor_NOTICE.txt`
- `tests/test_host_metrics_policy.cpp`
- `tests/test_hardware_sensor_plugin.cpp`
- `tests/test_native_sensors.cpp`, `tests/test_nvapi_sensors.cpp`
- `tests/test_sensor_snapshot_cache.cpp`, `tests/test_sensor_snapshot_diagnostics.cpp`
- `tests/test_clr_interop.cpp`

## NVIDIA values without the library (2026-12-30)

- LibreHardwareMonitor's `NvidiaGpu.Update` always runs its whole set of calls; one wanted GPU value costs all of them. Measured on an RTX 5070,
  median/max per call: `ClientPowerTopologyGetStatus` (power in percent) 7.5/24 ms, NVML PCIe throughput 31/53 and 27/42 ms; fan
  0.3 ms, voltage 0.6 ms, NVML power 0.02 ms. An effect on frame times is **not** shown: the PC was loaded, control windows had spikes too.
- With one hardware GPU, an NVIDIA one, `NvmlProvider` serves temperature, power and clocks, `NvapiProvider` fan, voltage, hotspot (`GetThermalSensors`
  index 1), memory temperature (index 2 on RTX 50, 7 on RTX 40, else 9, as the library maps it), and power when NVML refuses it.
  Exact selectors, `backend=lhm` and several GPUs still use the library.
- **A source per sensor (2026-12-31).** A selector may be `nvml`, `nvapi`, `windows` or `lhm`; `kMetricSources` (`common/config/hardware_sensor_source.h`) is
  the one table the loader, the plan and the settings page's lists follow, tests compare it with what the providers serve and the layout offers. A word
  the value has no such source for falls back to the default. The chosen source goes before `backend` and is the only one tried: otherwise
  `unavailable`, with a `the chosen source ... cannot read it` warning. NVML/NVAPI serve *chosen* values also beside another vendor's GPU (one NVIDIA
  card), where `auto` leaves the choice of GPU to the bridge. `lhm` reaches the bridge and the elevation service as `auto`; their protocol is unchanged.
- NVAPI serves its metrics even on a card that refuses them: the library asks the same functions, so bridging would only bring back its full
  update. Three failures in a row reduce a metric to every 30th sample. Outcome changes are logged as `[Sensors:NVAPI] <metric>: ... (status=)`.
- Power fallback: `NvAPI_GPU_PowerMonitorGetInfo` 0xC12EB19E (v1, 0xAA8 bytes, supported flag) and `PowerMonitorGetStatus` 0xF40238EF (v1, 0x59C
  bytes, total in mW at offset 8, no channel mask needed). Undocumented; RTSS's overlay editor source uses it. Within a few watts
  of NVML on the 5070, no elevation. Tester GTX 1050 Ti (driver 582.66): NVML refuses power (`metrics=0xc2`), RTSS shows it; the fallback is **unconfirmed there**.
- The RTX 50 hotspot needs PawnIO, thus the bridge. The provider names the exact sensor (`BridgeSensor`), and `HotspotOnlyHardware` then keeps
  the library's GPU part off. A selector other than `off` for any second GPU metric turns it on again.
- A metric that is `off`, or whose CPU/GPU display is off (`WithoutHiddenSensors`, clocks and voltage included), is neither probed nor sampled; the GPU load is
  not read either (`UpdateSystemMetrics(readGpuLoad)`), so benchmark reports lack it then. Native values are read once per `poll_interval_ms`
  on a fixed grid (`HardwareSensorSources::PollAt`); before, every 500 ms.

## Read times (2026-12-31)

- `common/ipc/sensor_read_times.h`: the sensors helper times every read (`Recorder`, median and highest of the last 60) and
  publishes them in a mapping of its own, `SensorTimes_<controller pid>`; the hook's shared memory is unchanged. The runtime
  reads it (`ce_sensors_read_times`, API 2.6), the page shows it (`GET /api/v1/diagnostics/sensor_times`, `js/sensor_times.js`).
- A look sets `wantedUntilMs` (5 s ahead); the helper then opens and reads the sensors without a game. Usage values need a game.
- Native metrics are read one `Sample` call each; `ReadTogether` names those that share a read (the two CPU clocks). The
  library's times are per hardware part and travel as `CE_LHM_TIMES\t<cpu>\t<gpu>\t<hotspot>` before a sample. The elevation
  service puts that line behind the terminator of its sample line, so service and client of different age still work.
- Log: `[Sensors] Read times (typical/highest us): ...` beside the 30 s summary.
- A sensor that never answers is asked only every 30th time; the skipped turns count as ~0 ms.

## Host telemetry and adapter identity

- GPU and VRAM polling is out of process and does not depend on whether the game uses DirectDraw, DX6/DX7, or a modern API. The old-API failure was adapter identification: the host previously ignored its target PID and required a nonzero hook-published LUID before initializing or filtering GPU counters.
- **A process with no GPU-engine counter instance is idle, not unreadable.** Windows publishes a `GPU Engine` instance for a process only while it has work on that engine. Marking a poll that found none as unavailable made the overlay's GPU row flap between a value and `--` at the poll rate whenever a title went briefly idle (Gothic II intro logos, session `20260914_190240`). `metrics_policy::GpuLoadIsReadable`: a resolved adapter plus a successful query is readable, and no matching instance means 0%. VRAM usage has the same instance behaviour but no truthful zero, so `VramUsageIsReadable` holds the previous reading across a bounded run of missing samples before giving up.
- A graphics-published adapter LUID is stamped with the publishing process ID. It wins when that PID is the selected game or a live direct child of it; the latter preserves the configured/injected parent as profile source while a split renderer owns final presentation. The sensor service resolves that parent relationship from the live process table instead of accepting any foreign publisher. When no trustworthy LUID is available, the host parses the target process's Windows `GPU Engine` PDH instances, selects the adapter with the highest non-video-engine load, and retains the prior process-derived adapter across a valid zero-load tie or a temporary missing sample. An ambiguous initial multi-adapter tie remains unavailable instead of guessing. This keeps multi-GPU selection deterministic without using API-specific guesses.
- **The adapter's GPU load is its busiest engine, never the sum of its engines.** Windows publishes one
  `\GPU Engine(*)\Utilization Percentage` instance per (process, adapter, physical engine), and those engines run
  concurrently - 3D, Compute and Copy can all be busy in the same microsecond - so adding them is not a fraction of
  elapsed time. CE summed every non-video instance and clamped the result to 100, which meant the reading sat on the
  clamp long before the GPU was busy. Frame generation is where that became unreadable: the generator's work lands on
  compute beside the game's raster on 3D, so Portal RTX `20260914_120049` stepping from 3x to 4x multi-frame
  generation - a measured drop from 47.8 to 36.0 base renders per second, a quarter of the render work - moved the
  reported load not at all. `metrics_policy::ResolveAdapterGpuLoadPercent` now sums within one engine, where
  processes genuinely time-share it, and takes the maximum across engines; `ParseGpuEngineKey` keys that grouping on
  the instance name from `phys_` onward so the engine's identity does not depend on which process used it. This is
  the aggregation Task Manager reports. Covered by `tests/test_host_metrics_policy.cpp`.
- Shared GPU usage, VRAM usage, and VRAM capacity have independent validity bits. A real 0% or 0 MB sample is therefore valid, while a missing/invalid counter remains unavailable. Adapter/source metadata and an even/odd publication sequence let the hook consume one coherent snapshot and clear old values when the source PID or adapter changes.
- LibreHardwareMonitor is never loaded into the controller, hook, Vulkan layer, or game. The bridge is first-party native code compiled into `captureengine.exe`: since 2026-09-03 there is no script, no interpreter, and no additional shipped file. The dedicated sensor service monitors the controller process lifetime, launches `captureengine.exe --sensor-bridge` suspended, assigns it to a kill-on-service-close job, and only then resumes it. The launch uses an explicit inherited-handle list, NUL stdin/stderr, a bounded stdout protocol, and a random named shutdown event. The bridge enables only the requested CPU/GPU visitors. `auto` GPU selection follows the device with the highest valid `GPU Core` load and retains the previous device across a tie; an ambiguous initial tie remains unavailable, while an exact identifier can pin another sensor. Apart from the derived CPU clock summary described below, within a device `auto` sensor selection is ranked and deterministic: exact preferred name, then the lowest-numbered instance of that name, then the previously selected identifier while it stays usable, and only then the highest current reading. The indexed and sticky tiers exist because the value comparison alone reselected a different sensor almost every poll on hardware that numbers its sensors - two idle `GPU Fan 1`/`GPU Fan 2` readings a few RPM apart alternated the reported fan and re-logged `Selected gpu_fan=` once per second. The native reader rejects malformed/non-finite/out-of-range output and retains the last validated snapshot while its backend is active. `max(5 seconds, 3 * poll interval)` now marks a delayed poll for diagnostics, without hiding hardware values (2026-10-13). Explicit unreadable samples replace prior readings; errors, exits, disconnects and subscription resets clear them. Acquisition timestamps are preserved through the privileged-service round trip.
- The bridge role hosts the .NET Framework 4 runtime that ships with Windows (`mscoree!CLRCreateInstance` -> `ICLRMetaHost` -> `ICorRuntimeHost`) and drives the managed library through four frozen mscorlib COM contracts: `_AppDomain` slot 37 (`CreateInstance`), `IObjectHandle` slot 3 (`Unwrap`), `_Object` slots 7/10 (`ToString`/`GetType`), and `_Type` slot 57 (`InvokeMember_3`). Name-based `IDispatch` is unusable in both directions: the CLR answers `GetIDsOfNames` with `E_NOTIMPL` for the mscorlib interfaces (their dispatch is typelib-backed and `mscorlib.tlb` is unregistered by default), and LibreHardwareMonitor's concrete hardware classes are internal, so their CCWs expose no class interface at all. `_Object::GetType` + `_Type::InvokeMember` reaches every public member regardless of COM visibility, and is the only mechanism `clr_interop.cpp` uses.
- The library is loaded with `Assembly.UnsafeLoadFrom`, never `LoadFrom`/`CreateInstanceFrom` (2026-12-28): .NET Framework refuses a file with the `Zone.Identifier` mark (`0x80131515`), and some unpackers put it on every file of the portable archive. All bridge metrics (CPU temperature/power, GPU fan/voltage) were then missing while NVML and PDH values showed. Marked dependency DLLs load once the library itself does. A failure reads `LibraryLoadFailed-0x<HRESULT>`; `Type::Invoke` unwraps the `TargetInvocationException`. Tests: `test_clr_interop.cpp` (each hosts the CLR in a child).
- Root hardware cannot be read from `IComputer.Hardware`: it is `IList<IHardware>`, a constructed generic type, and the runtime refuses to marshal one to a COM interface pointer (`InvalidOperationException`, HRESULT 0x80131509). The bridge instead binds the public `HardwareAdded`/`HardwareRemoved` events to two `System.Collections.Queue` instances via `Delegate.CreateDelegate` - relaxed parameter binding lets the `IHardware`-taking handler bind to `Queue.Enqueue(object)` - and drains them each poll. Below the roots, `IHardware.SubHardware` and `IHardware.Sensors` are plain arrays and marshal as SAFEARRAYs. `SensorType`/`HardwareType` ordinals are resolved from the loaded assembly's own metadata with `Enum.GetNames`/`Enum.Parse`, never hardcoded, and any `HardwareType` member whose name starts with `Gpu` counts as a GPU.
- Automatic CPU clock selection uses `captureengine/sensors/cpu_clock_policy.h`: physical `P-Core #N` readings alone form the hybrid average; conventional `Core #N` clocks form the all-core average. Bus/effective clocks and existing aggregates cannot contaminate it. Classified but unreadable P-cores do not fall back to E-cores or mixed aggregates. Aggregate-only backends and explicit sensor overrides remain supported. Synthetic identifiers report the averaging scope and readable core count through the existing selection-change diagnostic. Regression coverage: `tests/test_cpu_clock_policy.cpp` (2026-10-05).
- Sensor selection lives in `captureengine/sensors/sensor_selection_policy.h` as dependency-free logic with direct unit coverage in `tests/test_sensor_selection_policy.cpp`; the same header declares the twelve-metric wire order (eleven configured selectors plus the derived maximum CPU core clock), maxima and zero-rejection rule that `sensor_plugin.cpp`'s parser reads, so the emitter and the parser cannot drift.
- Sensor retention was source/test cross-checked on 2026-10-13. `SensorSnapshotCache`
  is shared by the local/privileged bridge and broker, so neither layer can expire
  a validated value solely because polling is late. Missing sequence/time and
  future timestamps remain unavailable. `[Sensors:LHM] Sample state` reports backend
  activity, current/delayed/unavailable state, unchanged acquisition age, sequence
  and a ten-field readable mask. `ChangeGate` keys only activity/state/readability
  and counts repeats; value/sequence changes produce no polling-rate noise. The mask
  follows the bridge wire order, independently of shared host-metric validity bits.
  Deterministic tests exercise 5/30-second boundaries, longer delays, explicit
  invalidation/recovery, service serialization and the real overlay row formatter.
  Actual provider delay/CPU-load attribution and an installed game retest remain
  open; the original session lacks bridge-age diagnostics.
- Since 2026-09-03 CaptureEngine installs the LibreHardwareMonitor closure itself instead of asking the user to assemble it. `tools/build/build_lhm_plugin.py` fetches the official v0.9.6 `LibreHardwareMonitor.zip` over HTTPS, verifies it against a pinned SHA-256 **and** byte size, and extracts exactly four hard-coded base names: `LibreHardwareMonitorLib.dll`, `System.Memory.dll`, `System.Numerics.Vectors.dll`, `System.Runtime.CompilerServices.Unsafe.dll`. Destinations are built from that constant list, never from archive member paths, so a traversal entry cannot escape the plugin directory; duplicate candidates, oversized members, non-PE payloads, and a Microsoft dependency that lost its Authenticode certificate are all refused rather than resolved. A verification failure is fatal; an unreachable network is not, because the integration is optional. `installed-files.json` records the per-file digests so a later build re-installs a tampered or stale file. Covered by `tools/tests/test_lhm_plugin.py`.
- The release archive's plugin allowlist is those four files plus the directory README. Everything a user adds locally - the GUI executable, PDBs, storage/SMBus helpers - is still excluded, and `tools/licenses/LibreHardwareMonitor_NOTICE.txt` now carries the MPL-2.0 source-availability statement that shipping the binary requires. The package allowlist excludes every locally added plugin DLL/notice, and `tools/licenses/LibreHardwareMonitor_NOTICE.txt` records MPL-2.0/source/third-party references and the combined-redistribution boundary.
- All telemetry readers first validate the shared-memory ABI's exact version, size, and layout fingerprint. ABI 48 added the display-timestamp stream, ABI 50 added optional hardware-sensor values, ABI 51 added final-output timing metadata, ABI 52 added `OverlayConfig::showSystemLatency`, ABI 53 scopes Vulkan/DLSS FG publications to their renderer process tree, ABI 54 adds the runtime `PresentStart` associated with each display-timing sample, and ABI 55 appends the hardware-sensor CPU/GPU core clock, GPU memory clock and GPU core voltage; ABI 68 adds an independently valid highest physical CPU core clock (2026-10-05). Version/fingerprint isolation prevents an old reader from interpreting shifted fields; range/finite/validity checks remain a second line of defense.
- Per-core load calculation rejects regressing kernel/user/idle counters, addition overflow, and idle-underflow before computing and clamping the busy percentage. This prevents a genuine counter discontinuity from becoming an unsigned multi-billion-percent value independently of ABI validation.
- RAM publication is independent of CPU load. The earlier `RAM: -` case came from copying RAM only when the CPU sample was greater than zero; a valid RAM sample now updates even when CPU is unavailable or exactly 0%.
- DirectDraw overlay-only runs publish the first DXGI adapter's LUID without creating a D3D9 helper device. A recording run replaces it with the exact adapter of its D3D11 capture device; PID inference covers startup and any path that cannot publish an exact LUID.
