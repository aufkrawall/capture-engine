# Performance Priority Settings

Last cross-checked: 2026-12-23 (absolute priority against two-second pauses); 2026-07-18 (overlay queue option relocation, adapter-aware HAGS auto policy, priority readback/persistence, and capture-thread QoS)

## Overview

The `[Performance]` section controls three independent priority mechanisms. The injected overlay's queue setting now lives with `[Overlay]`. They are not interchangeable:

- `process_priority`: media process CPU priority via `SetPriorityClass`.
- `gpu_priority`: D3D11 device GPU thread priority via `IDXGIDevice::SetGPUThreadPriority`.
- `gpu_scheduling_priority`: media process GPU scheduling class via `D3DKMTSetProcessSchedulingPriorityClass` resolved from `gdi32.dll`.
- `[Overlay] copy_queue_priority`: D3D12 overlay DIRECT queue priority. Despite the name, it is not a COPY queue and no D3D12 COPY queue is currently created by CE.

## `process_priority` (CPU Process Priority)

**Config:** `[Performance] process_priority`
**Generated default:** `high`
**Parser fallback:** missing uses `high`; invalid explicit values use `above_normal`
**Values:** `idle`, `below_normal`, `normal`, `above_normal`, `high`, `realtime`

**Scope:** Media subprocess only. Controller, Inject, Logger, Sensors, and the injected game process do not read this setting.

**Mechanism:** `ApplyMediaProcessPriority()` maps normalized config strings to Win32 priority classes and applies them through `SetPriorityClass(GetCurrentProcess(), ...)`. `realtime` is now implemented; use it only as an explicit diagnostic because it can starve unrelated work.

**Source anchors:**
- `common/config/config.h` (`AppConfig::processPriority`)
- `common/config/config.cpp` (`NormalizePriorityString`, default config generation, `[Performance]` parsing)
- `captureengine/config.ini.template` (`[Performance]` comments/default)
- `captureengine/media/media_main.cpp` (`ApplyMediaProcessPriority`, `ApplyMediaPrioritySettings`)
- `tests/test_config.cpp` (`ParsePerformancePriorityValues`, invalid fallback test)

## `gpu_priority` (D3D11 GPU Thread Priority)

**Config:** `[Performance] gpu_priority`
**Generated default:** `7`
**Parser fallback:** `7` when absent
**Values:** integer `-7..7`; `0` means adaptive/neutral unless encoder pressure triggers a temporary raise.

**Scope:** CE D3D11 devices, not the whole Windows process. It affects the encoder D3D11 device and WGC capture D3D11 device. With `wgc_same_device_capture=true`, WGC uses the encoder/media D3D11 device. With dedicated WGC capture, `WGCCapture::SetGpuPriority()` applies it to the dedicated capture device.

**Mechanism:** `IDXGIDevice::SetGPUThreadPriority(priority)` on the relevant D3D11/DXGI device. This is the second half of OBS's GPU-priority workaround, and CE already had it before the D3DKMT process scheduling class was added.

**7 is an absolute priority** since 2026-12-23: `ce::platform::SetGpuThreadPriority()` (`common/platform/gpu_thread_priority.h`) passes `0x40000000 | 15` and falls back to the relative 7 when Windows refuses. It reads back as 0, so the log says `absolute=1` instead of comparing. Only for the devices CE captures and converts on: with NVENC's two devices at 15 as well, the first pass's warm-up took two of the game's GPU turns instead of one (11 instead of 0-3 of 480 slots lost beside 15 game fps, all at the start).

### Two-second pauses

With HAGS on and a load that fills the GPU, Windows' or the driver's GPU scheduler sometimes leaves one D3D11 device's work alone for 2.0 s (1.97-2.00 s, now and then less) while the load runs on undisturbed. It hits mostly the first work of a new process, in CE's encoder also a conversion 1.5-1.9 s into a recording. `ID3D11Fence` really is not reached; no event is logged. Seen in both scheduling states of `nvenc-encoding.md` ("A game that fills the GPU").

| Priority of the conversion device (process class HIGH) | Paused starts, 15 and 140 game fps |
|---|---|
| relative 7 (CE until 2026-12-23) | 42 of 86 |
| relative 0 | 7 of 14 |
| absolute 15 (encoder device relative 0 or 7: 30 starts, 15 as well: 11) | 0 of 41 |
| absolute 16 (accepted, works like none) | 7 of 21 |
| absolute 30 (OBS's value) | refused without administrator rights |
| process class REALTIME | 0 of 47 |

- **What ends a pause that has begun:** a new D3D11 device with one submit. 4 of 4 pauses ended at the next game frame, about 60 ms after it;
  6 of 6 with more submits on the paused device and 4 of 4 with `Trim()` ran to the end, as did pauses with no submits, a changed thread
  priority or process class (even REALTIME). Not built in: the priority keeps the pause from happening.
- CE's own encoder beside 15 game fps: 0 pauses in 60 recordings with absolute 15, about 1 in 10-30 before.
- It needs no NVENC work: the same with conversions only.
- REALTIME would do as well, but it needs rights on other PCs and ranks CE above the desktop; absolute 15 stays below the real-time range.
- Reproduced with a benchmark program outside the repository (two devices, 62 shared 4K textures, one conversion per 8.3 ms, beside a D3D12 load). RTX 5070, driver 621.47, Windows 11 26300.
- A recording's log shows it as `convWait` near 2 s in `[VideoEncoder Timing]`, or `blocked` when the queue filled meanwhile.

### The bad GPU state

Machine-wide on the RTX 5070 (driver 621.47, HAGS, Windows 11 26300) until the next restart: beside a program that fills the GPU, every other program
gets one GPU turn per game frame instead of several.

- **Trigger, three controlled flips (2026-12-24):** a program that fills the GPU is killed. 3 of 12 such kills switched the state, with and without another program's
  GPU work waiting. 18 rounds without such a kill never did (normal ends, programs that ended in the middle of their GPU work,
  CE's encoder or a waiting program killed). A game that crashes or is ended by force has the same shape. No event is logged.
- **Nothing else is needed for it:** the second flip came at stock clocks (14,001 MHz memory; power limit 85%), with the tuning tool uninstalled and CE, Afterburner and RTSS
  not running; the third the same way at 100% power, 7 minutes after a restart, on the 4th kill of a series with no other rounds before it. So it
  looks like chance per kill, about one in four.
- **With HAGS off it did not happen:** 0 of 60 kills after a restart (against 3 of 12 with HAGS on p = 0.004). Waits beside the load stayed at
  a median of 3.8-4.8 ms after every kill. Single outliers of 20-35 ms (about 1% of waits) belong to HAGS off, so judge the state by the median, not by
  the longest wait. With HAGS on, the flips of 09:37 and 15:21 were confirmed by repeated checks, the one of 15:07 was read once (33 ms).
- **A turn is about 1.5-2 ms of GPU time, however many submits it holds** (13 x 0.12 ms, 5 x 0.4 ms, 2-3 x 1.2 ms), then the
  game runs its whole frame. So CE gets about 2 ms x game fps per second: at 30 game fps 0.5 ms per frame of a 120 fps recording, at 15
  0.25 ms. Less GPU time per frame is what helps; a D3D12 compute queue, other priorities and process classes do not.
- **Ways back that failed:** loads that end by themselves, more kills, a real-time class load or program, 20 s without load. Only a restart helped.
- **Do not repeat these tests on a PC in use.** After 12 minutes of them in the bad state the PC crashed on 2026-12-24. Order, from the event log and the live dump
  (`WATCHDOG-20261224-0949.dmp`, 0x141): 09:49:38.0, within about the first second of a benchmark that gave 120 jobs a second in turn to two D3D11 devices
  of one process beside a 15 fps load, `nvlddmkm` logs 61 errors (153) in one second, one of them "UCodeReset TDR" (GPU firmware). The next run
  (three devices, started 09:49:41) never got past a driver query: the driver tore down other programs' GPU queues under one lock. 09:49:44 Windows
  resets a GPU engine; then bugcheck 0x119 (2, 0xC000000D), the driver refusing a command. CE was open in the tray without a capture.
- **What is left to separate:** GPU firmware and driver from Windows' side of HAGS (a program cannot). Ruled out besides the list
  above: CE, overlay or RTSS modules in the test programs (dump: only Windows' and NVIDIA's) and a common Windows event at the three switches up to that
  morning. No WHEA error in 60 days. No newer driver than 621.47 and no matching known bug found; closest is an RTX 5090 stuck until a reboot
  after killed CUDA programs (Linux). **The crash is a separate question:** it happened with +3000 MHz on the memory and an undervolt curve and was not repeated.
- **Rejected:** spreading CE's work over several devices to get more turns. Two programs waiting at once took turns with each other (2450
  instead of 200 pieces per second each) and held the game up for over 400 ms, and the crash came while this was tested within one program.

- **CE notices it while recording** (`mediaengine/video/gpu_turn_monitor.*`, fed by the encoder thread): over windows of 5 s, about one GPU
  turn per new game frame although repeats ask for more, and a typical (median) wait of a conversion of at least 0.3 game frames (good state 0.14). The verdict changes
  after two such windows in a row; one that cannot be judged ends the row, or two slow scenes far apart would count as a lasting state. A recording without repeats is not judged: one conversion per frame has one turn per frame in any state.
  `[GpuTurns]` logs each change and a total at the end of the recording. The overlay's advice to restart (`GpuSchedulingStuck`)
  needs HAGS on and an NVIDIA card (`RestartRestoresGpuTurns`). Nothing else depends on it: no setting, no scheduling.
  The overlay says it once per recording. Home shows it until the PC restarts: `StuckGpuScheduling` (`runtime/core/`) keeps the finding in the
  volatile key `HKCU\Software\CaptureEngine\UntilRestart`, which Windows drops at the restart (and at a sign-out, after which the next finding sets it again).
  A later healthy verdict does not clear it, because a light scene looks healthy in the bad state too.
  In simulations it notices every stuck case from 10 to 75 game fps unless the encoder itself cannot keep up, and first blames a healthy
  scheduler at a typical wait of half a frame. AV1 recordings whose repeats are "show existing" packets hand over no repeats and are not judged either.
- **Only D3D11 work tells the states apart:** a D3D12 direct queue of normal priority gets one turn per game frame in the good state too (HAGS off). A probe
  has to use D3D11, as CE's conversion does.
- **Stand-alone reproduction for a report to NVIDIA:** `hags-kill-repro`, a repository of its own beside this one. Not run with HAGS on yet.

**Limits:** This can prioritize CE's D3D11 work after WGC frames arrive, but it cannot force DWM/WGC to deliver frames on time. In `installed/captureengine/logs/sbwgc`, warmed WGC copy/convert was about 15 us while callback/source gaps reached tens to 100 ms, so the observed roughness was mostly upstream WGC delivery, not CE copy/encode priority.

**Source anchors:**
- `common/config/config.h` (`VideoConfig::gpuPriority`)
- `common/config/config.cpp` (`[Performance] gpu_priority` parsing)
- `mediaengine/video/video_encoder.cpp` (`ApplyGpuThreadPriority`, adaptive pressure handling, init application)
- `captureengine/media/wgc_capture.cpp` (`WGCCapture::SetGpuPriority`)
- `captureengine/media/media_main.cpp` (`StartWgcRecordingCapture` call)

## `gpu_scheduling_priority` (D3DKMT Process GPU Scheduling Class)

**Config:** `[Performance] gpu_scheduling_priority`
**Default:** `auto`
**Values:** `auto`, `off`, `idle`, `below_normal`, `normal`, `above_normal`, `high`, `realtime`

**Scope:** Media subprocess only. This is intentionally not applied in the injected game process; raising the game's process scheduling class would make capture compete against an even-higher-priority game and defeat the purpose.

**Mechanism:** `ApplyMediaGpuSchedulingPriority()` resolves `D3DKMTSetProcessSchedulingPriorityClass` and `D3DKMTGetProcessSchedulingPriorityClass` dynamically from `gdi32.dll`, then requests the configured D3DKMT scheduling class for `GetCurrentProcess()`. After a successful set call, CE re-queries the class and logs `verified=1` only when readback matches the requested class. Failure or readback mismatch is non-fatal but logged with requested/current/previous class, elevation state, set NTSTATUS, and readback status.

**Automatic policy:** CE queries WDDM 2.7/2.9 scheduling caps by the actual capture-adapter LUID through dynamically resolved D3DKMT calls. Confirmed HAGS-on selects `high`; HAGS-off or unavailable/failed queries select `above_normal`. Adapter identity, driver, Windows build, HAGS support/default/enabled state, query/close status, selected class, and process-class readback are logged. Inject defers resolution until the publisher LUID exists and re-evaluates after adapter changes. Automatic policy never selects `realtime`; explicit values remain authoritative.

The requested D3D11 relative priority is retained and reapplied after WGC shared/dedicated device rebuilds before WGC/duplication starts, with `GetGPUThreadPriority` readback. Encoder threads use Pro Audio MMCSS/high; WGC callback, DXGI acquisition, and inject ingest use Capture MMCSS/high. Execution-speed throttling is disabled, with a checked highest-priority fallback only when MMCSS cannot be established.

**Admin/elevation:** `high`/`realtime` may fail without elevation depending on OS/driver policy. On the developer machine, direct probing showed `high` and `realtime` can be set and read back from a non-elevated process, but runtime logs should still be judged by `verified=1` rather than by the set-call status alone.

**WGC expectation:** This may help WGC if CE's own D3D11 copy/convert/encode work is losing GPU scheduling. It will not directly prioritize the Windows/DWM/WGC producer path that delivers `Direct3D11CaptureFrame` objects to CE.

**Source anchors:**
- `common/config/config.h` (`AppConfig::gpuSchedulingPriority`)
- `common/config/config.cpp` (`gpu_scheduling_priority` generation/parsing)
- `captureengine/config.ini.template` (`[Performance] gpu_scheduling_priority`)
- `captureengine/media/media_main.cpp` (`ApplyMediaGpuSchedulingPriority`, dynamic D3DKMT lookup)
- `tests/test_config.cpp` (default, parse, invalid fallback coverage)

## `copy_queue_priority` (D3D12 Overlay Queue Priority)

**Config:** `[Overlay] copy_queue_priority` (legacy `[Performance]` location remains supported)
**Default:** `normal`
**Values:** `low`, `normal`, `high`

**Mechanism:** Parsed into shared memory as `low=0`, `normal=1`, `high=2`; consumed by `InitOverlaySync()` when creating the overlay's dedicated D3D12 command queue. `high` sets `D3D12_COMMAND_QUEUE_PRIORITY_HIGH`.

**Important correction:** This queue is `D3D12_COMMAND_LIST_TYPE_DIRECT`, not `D3D12_COMMAND_LIST_TYPE_COPY`. `low` and `normal` are effectively equivalent for the current code. The name is retained for compatibility with existing configs.

**Source anchors:**
- `common/config/config.h` (`AppConfig::copyQueuePriority`)
- `common/config/config.cpp` (`copy_queue_priority` parsing)
- `common/ipc/shared_defs.h` (`copyQueuePriority_`)
- `captureengine/injection/inject_main.cpp`, `captureengine/ipc.cpp` (shared-memory propagation)
- `hook/d3d12/dx12_hook_main.cpp` (`InitOverlaySync` queue creation)

## D3D12 COPY Queue / HAGS Findings

Current code creates no D3D12 COPY queues. DX12 inject capture uses D3D12 resources but records a DIRECT command list and submits the capture copy to the game's command queue (`SharedCaptureD3D12::CaptureFrame`). WGC is based on `Direct3D11CaptureFramePool` and obtains `ID3D11Texture2D` surfaces from WinRT, then copies/converts via the D3D11 immediate context.

D3D12 COPY queues remain plausible for a DX12 inject-only experiment, but not a guaranteed fix:

- D3D12 exposes direct/compute/copy queue types, but cross-queue ordering is explicit; CE would need correct fences/resource-state ownership and must avoid stalling Present.
- A COPY queue does not guarantee independent hardware bandwidth or favorable scheduling under saturation on every driver/GPU.
- If the game/present path has to wait for capture-copy completion, the added synchronization can erase the benefit or regress smoothness.

For WGC, a D3D12 COPY queue rewrite has lower probability and higher risk. WGC delivers D3D11/WinRT surfaces; bridging to D3D12 would require share-handle/import feasibility and would not fix late DWM/WGC frame delivery. The `sbwgc` evidence showed copy health was OK while callback/source gaps dominated.

HAGS remains context, not a guarantee. D3DKMT class and D3D11 relative-priority controls are scheduling hints; they do not reserve GPU engines, memory bandwidth, or compositor delivery. The larger reliability gains come from nonblocking safe slot reuse, event-driven ingest, callback-free prewarm, and CFR-safe overload behavior.

## Open Questions / Stale-risk

- Runtime validation needed: compare `gpu_scheduling_priority=off` vs `high` under the same 100% GPU WGC and inject scenarios. Log must show `verified=1` for the D3DKMT class request before attributing any result to it.
- If `high` helps but fails unelevated, document the exact NTSTATUS and whether CE should surface an elevation hint.
- A DX12 inject COPY-queue prototype should be proof-first and config-gated, with per-frame telemetry for submit delay, copy fence age, slot-busy drops, and Present/ECL timing before considering a larger rewrite.
