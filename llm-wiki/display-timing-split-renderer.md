# Games whose pictures come from another process

Last verified: 2026-12-26 (code and unit tests; **no hardware run yet**). Stale risk: medium until a game with a separate
renderer has been seen following this path.

Sources: `captureengine/display_timing/display_timing_presenters.{h,cpp}`, `display_timing_service.cpp` (`UpdateTargets`),
`hook/metrics/performance_metrics_source.cpp`, `tests/test_display_timing_presenters.cpp`, `tests/test_frame_timing_state.cpp`.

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
- **Inferred, not proven:** the mod presents from a process of its own. The other reading is broken tracing on that PC (the
  user had no display times in other tools either). The log could not tell the two apart.

## Reading the next log

- `PID x (..) presents nothing itself; its child PID y (..) presented n times`: the inference was right.
- `Windows reports no presents of any program`: tracing is broken on that PC.
- `Windows reports no presents of PID x or of a process it started, but n of m other programs`: tracing works, and the
  renderer is neither the game nor a child of it. No names of other programs are logged.
