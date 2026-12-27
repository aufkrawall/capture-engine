# Attaching to a DirectDraw game that is already running

Last verified: 2026-12-26 (code, unit tests, the panel against Windows' own DirectDraw; **no game run yet**). Stale risk:
medium until a wrapper game has been attached late.

Sources: `hook/ddraw/ddraw_late_attach_policy.h`, `ddraw_late_attach.{h,cpp}`, `ddraw_hook.cpp` (`DDrawHook::Init`),
`ddraw_hook_overlay_panel.{h,cpp}`, `ddraw_hook_overlay_composite.cpp`, `legacy_d3d_texture_bindings.h`,
`tests/test_ddraw_late_attach.cpp`, `tests/test_legacy_d3d_texture_bindings.cpp`. The overlay ways themselves are in
`overlay-rendering.md`.

## Why a running game got nothing

A DirectDraw object reaches CE through the hooked `DirectDrawCreate(Ex)`, or through CE's own bootstrap object. With
`d3d9.dll` or `d3d8.dll` in the process the bootstrap waits for proof that the game uses DirectDraw, and that proof is the
create call. A running game has made it already, so CE waited for ever. Session (0.1.7169, Gothic II with a path-tracing mod
whose folder brings `ddraw.dll`, `d3d9.dll`, `d3d11.dll`, `dxgi.dll`): `deferring synthetic bootstrap (higherLevelDevice=0
d3d9=1 d3d8=0 directDrawEvidence=0)`, no overlay; after a restart the same build drew it.

## What decides (`Choose`)

- The bootstrap that ran before runs as before. Only where it used to wait is there something new, and only if the process
  already had a window when CE looked.
- Windows' own `ddraw.dll` with `d3dim700.dll`/`d3dim.dll` loaded: the game uses Direct3D 6/7. Full bootstrap.
- The program imports `DirectDrawCreate*` and nothing from `d3d9.dll`/`d3d8.dll`: `Probe`.
- Anything else waits. A game seen creating a Direct3D 8/9 device is never touched (BioShock Infinite crash family).

`Probe` creates one `IDirectDraw7` on the game's window thread and hooks its tables, `IDirect3D7::CreateDevice` included. No
primary surface, no device: a wrapper may start its renderer with the first device. In Windows' DirectDraw an 8x8 memory
surface leads to the surface table. A wrapper may keep one cooperative level for the whole process, so CE sets none there; it
asks for the GDI surface, and otherwise the game's next `CreateSurface` leads to the table.

## How the overlay is drawn then

- **Native Direct3D 7:** a device from before CE may be used once the game itself has bound stage 0 (`TextureBindingSet::
  Knows(0)`). The sidecar replaces only that binding, and CE owns a reference to what the game bound. The device table must be
  hooked for it, which needs the full bootstrap; behind a wrapper the device stays out of reach until the game makes a new
  one, for example with another resolution.
- **CPU composite behind a wrapper:** blending has to lock the picture, and that waits for the GPU. The session measured
  60 to 66 ms for each lock against 23 ms for a whole frame. `CompositeRoute` therefore leaves blending when it takes more than
  half of the time between two pictures, three times in a row, and copies an opaque panel from a memory surface over the
  picture instead. If the panel is just as slow or is refused, a late attach turns the composite off and the log asks for a
  restart; otherwise blending comes back and stays. Windows' own DirectDraw always blends, since its surfaces are memory.
- Partial updates of the visible surface keep blending: a panel could not be taken away again where the game never draws.
- The panel's surface keeps the game's DirectDraw object alive, so it is released with the other composite resources, before
  the game makes a new primary surface.

## Rejected

- A Direct3D 7 device of CE's own behind a wrapper, only for its table: it may start a second renderer.
- Searching memory for the game's device.
- `SetCooperativeLevel` on a wrapper's object: it could take the game out of full screen.

## Reading the log

- `DDraw: Export hooks active; bootstrap=late attach (...)` with every fact that went into the choice.
- `DDraw: Late attach (...): DirectDraw calls are hooked; so are the surfaces | the surfaces follow ...`.
- `DDraw: Overlay way -> opaque panel | blending | off ...` with the measured times.

For any game, not only DirectDraw (`hook/runtime/attach_report.cpp`):

- `[GraphicsAPI] loaded at attach: ddraw=game d3d9=game d3d12=windows`: which graphics libraries were there before CE made
  anything of its own, and whether each came with Windows or with the game. `D3D12Core` means a Direct3D 12 device was asked for.
- `[ChildInject] The game started <file name> (pid=N), which is no target of its own`: a second process that may do the
  drawing. File name only, each once, twelve at most.
- Home in the Web UI shows a hint once an injected game has reported no graphics API for 20 seconds.
