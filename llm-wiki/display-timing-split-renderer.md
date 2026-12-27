# Games whose pictures come from another process

Last verified: 2026-12-26 (code and unit tests; **no hardware run yet**). Stale risk: medium until a game with a separate
renderer has been seen following this path.

Sources: `captureengine/display_timing/display_timing_presenters.{h,cpp}`, `display_timing_generator.{h,cpp}`,
`display_timing_service.cpp` (`UpdateTargets`), `common/ipc/renderer_output.h`, `hook/metrics/renderer_generation.{h,cpp}`,
`hook/metrics/performance_metrics_source.cpp`, `tests/test_display_timing_presenters.cpp`, `tests/test_renderer_generation.cpp`,
`tests/test_frame_timing_state.cpp`.

## Why

Some games hand their pictures to a second process: a bridge that gives a 32-bit game a 64-bit renderer starts that
renderer as a child, and only the child presents. The hook counts frames in the game, but every display event carries the
child's process ID. The hook announces a child only for Vulkan, and only when it runs in the child too
(`inheritedRendererClaim`, LUID publisher).

## What the service does

- `Census` counts presents of every process in windows of 2 s: the runtime's Present and the present packet, the larger of
  the two (DirectDraw has no runtime event). At most 64 processes.
- `RendererSearch` runs with the target update (500 ms, outside the trace callback's lock). A game with 10 or more presents
  in a window is followed itself. A game with none is searched for a process it started, directly or through helpers, that
  has 10 or more; the busiest one becomes `DisplayTimingTarget::rendererPid`, which the publication and the shared block
  already knew. It stays until the game presents itself or the child is gone, so a loading pause changes nothing.
- Ancestry: Windows reuses process IDs, so a parent younger than its child, or one whose start time cannot be read, is not
  believed. The process list is read only for a silent game, once per window.
- A renderer the hook announced always wins.

## Frame generation in the renderer

The hook runs in the game, so it counts the frames the game makes. The renderer presents those and the generated ones, and
its generator (FSR, DLSS, XeSS) is loaded there, out of the hook's sight: the overlay read half the rate and no frame
generation.

- Per window the service publishes one 64-bit value, `SharedDisplayTiming::rendererOutput` (ABI 93): the renderer's presents
  per 1000 s, the generator its modules name, and a sequence number. The number belongs to the window, not to the report:
  all games followed at once get the same one, or none of them sees two neighbouring windows. Only for a renderer `RendererSearch` found; one the
  hook announced has the hook in it. Modules are read for a new renderer and then every fifth window.
- `renderer_generation::Detector` divides that rate by the game's own frames over the same window. A whole number from 2 to
  6 (within 8%), twice in a row, **and** a loaded generator is frame generation with that factor. A loaded generator alone
  may be idle, and a bridge that repeats pictures may reach a whole number. Something in between changes nothing.
- `PerformanceMetrics` keeps the two sources apart: a generator in the game's own process wins, otherwise the renderer's
  stands, whatever a present path publishes. The game's Presents then count as application frames for the latency estimate.
- The FPS limiter and the capture pacing do not use it (`g_FGCompat` stays off): they pace the game's own frames.
- As far as we know AMD ships FSR 4 only as 64-bit libraries (`amdxcffx64.dll` in the driver), so a 32-bit game with it
  should always have a 64-bit process next to it. Not checked against AMD's documentation.

## What the overlay does without display times

`FrameTimingState::DisplayStarting` ends after 2 s of presenting without one display interval (a gap between two draws
counts 250 ms at most). The graph then shows Present times as `Present (no display data)` until the first interval arrives.

## The session behind it (0.1.7169, Gothic II with a DX12 path-tracing mod, RX 9070 XT, 240 Hz VRR)

- `Frame timing source: presentation (state='Display starting' ... publishAgeUs=-1)`, then `[OverlayGraph] draws=400
  samples=400 samePosition=400` to the end, at 42.7 fps counted from the Presents.
- Sensor health for the game's process: runtime presents, packets and flips all 0, while vertical blanks (about 105 a
  second) and input events arrived. So the trace session delivered, and nothing carried the game's ID.
- After the restart CE's hooks on the system's DXGI factory functions, which log every call, saw none, and no D3D12 use was
  ever seen in the game's process; the mod's library imports `CreateProcessW`.
- The user had FSR 4 frame generation on; the overlay read the base rate (42) and `fg=0`. `Gothic2.exe` is 32-bit and had no
  AMD, FFX or FSR module among 103, which fits a separate 64-bit renderer.
- **Inferred, not proven:** the mod presents from a process of its own. The other reading is broken tracing on that PC (the
  user had no display times in other tools either). The log could not tell the two apart.

## Reading the next log

- `PID x (..) presents nothing itself; its child PID y (..) presented n times`: the inference was right.
- `Frame generators loaded in the renderer PID y: FSR (n modules read)`: 0 modules read means the process could not be asked.
- Overlay log `Frame generation (FSR) in the separate renderer: 2x, ...`, or `... has no known frame generator loaded` with
  both rates: then the module table in `display_timing_generator.cpp` misses the one that mod uses.
- `Windows reports no presents of any program`: tracing is broken on that PC.
- `Windows reports no presents of PID x or of a process it started, but n of m other programs`: tracing works, and the
  renderer is neither the game nor a child of it. No names of other programs are logged.
