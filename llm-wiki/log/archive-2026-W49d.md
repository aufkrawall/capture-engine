# llm-wiki Log - Archive 2026-W49d

### 2026-12-03 - CE's overlay on the clean pre-third-party copy for Vulkan, D3D9, D3D8 and OpenGL

- Request: with `capture_include_third_party_overlays=false` keep CE's overlay in the recording/screenshot on every API,
  GPU only, no CPU composite. D3D12/11/10 draw onto the capture slot (mirror); the rest cannot, so each holds one GPU copy.
- Vulkan (48e769ed): slots are D3D11/encoder-shared, TRANSFER-only, UNORM-normalized, while the overlay render pass and
  pipeline are swapchain-format, so a holder image of the swapchain's format is copied at the overlay's submit, CE's
  overlay pass draws onto it in the same command buffer (`VulkanBackend` mirror: end pass, begin the holder's), and the
  present reads it. Only when the submit queue is the swapchain's present queue and graphics-capable (`PlanHold`): one
  queue orders copy -> overlay -> reads and the next frame's copy, with no CPU wait. Fence-only submit covers the slot.
- D3D9 (2d793e1a): topology A (overlay hooks Present above CE, begins its scene first) copied at BeginScene before CE's
  overlay existed. Now the snapshot surface is held (`PlanBeginSceneHold`; empty when the game's EndScene already drew
  CE's overlay), mirrored in DrawDX9Overlay, read at the Present site or, in nested-EndScene mode, after CE's overlay in
  that nested scene. Also fixed: a cadence-skipped frame at BeginScene was not settled, so the Present site asked again
  and could record the back buffer RTSS had drawn into.
- D3D8 (56b4c48a): CopyRects back buffer -> render-target holder at the overlay's BeginScene, DX8Backend mirror (no depth
  buffer bound for it), Present publishes the holder (`PlanPresentCapture(..., heldForCeOverlay)` -> `useHeldCopy`). The
  capture readback itself stays CPU (sysmem CopyRects), as before.
- OpenGL (7fd8fc9f): blit into a per-context held FBO at the overlay's first GL call (bindings, unpack buffer and scissor
  restored), OpenGLBackend mirrors both draw paths, the swap reads it with `OpenGLCapture::Source{cadenceDecided}`;
  forgotten on wglDeleteContext; a held screenshot never read is completed as failed.
- Verified: unit tests only (`VulkanHeldCleanFrame.*`, `Dx9PreThirdPartyCaptureTest.*`, `Dx8PreThirdPartyCaptureTest.*`,
  `OpenGLPreThirdPartyCaptureTest.*`), syntax checks, closing gate. No hardware run; no flow test (flow host is D3D12).
  DirectDraw unchanged (CPU capture; exclusion still wins over CE's overlay there).
- Gate findings, fixed: (1) `MirrorTargets` stored `uintptr_t`, truncating 64-bit `VkFramebuffer` in x86 (fb4f5d6f:
  64-bit storage, `AddHandle`/`HandleAt`); (2) the x64 hook's TLS template hit 16416 > 16384 bytes
  (`tools/verify_pe_hardening.py`) from ~40 bytes of new `thread_local` markers - it had only ~16 bytes headroom, so
  new per-frame state goes into module state keyed by thread id, not TLS (f0cec658); (3) `%p` with a Vulkan
  non-dispatchable handle shifts later varargs on x86: use `LayerLogHandle` + `0x%llx` (55c2b08e; ~20 older sites in
  untouched files still warn). Gate 0.1.7582 passed (flow + unit tests, package).

### 2026-12-03 - CE's overlay gone after RTSS injected into a running D3D12 game

- Evidence: Strange Brigade DX12 + Steam on 0.1.7577 (`20261203_000959`), RTSS loaded at 00:11:03. From then on
  `[OVERLAY VISIBILITY] INTERRUPTED/UNPROVEN ... gate=zero-ecl-skip`, `FG-composed inheritance refused` (2000+), and
  ~22k `Ignoring command-list count from third-party overlay caller RTSSHooks64.dll` on the game's queue - from the
  game's render thread and a worker thread on a second queue, i.e. the game's own submissions. The queue slot still held
  D3D12Core's method with CE's inline patch intact (`liveEntry=...9820`, `overlay-owned`).
- Root cause: RTSS (Detours-style, follows entry jumps) hooks the code behind CE's entry patch, so CE's detour sees RTSS
  as the immediate caller of every submission. `IsOverlayOwnedEclSubmission` trusted "overlay caller + CE owns the
  entry" as proof of the overlay's own work; the frame count stayed 0 and `ShouldSkipProcessFrameForZeroECLPresent`
  skipped every Present. Checking CE's own code bytes would not work: RTSS also restore-calls-repatches some hooks.
- VALIDATED 0.1.7579 (`20261203_004645`): RTSS late inject logs `forwarding the application's lists`, no `zero-ecl-skip`;
  the excluded recording kept 120/120 unique ticks at a 183 fps source (d055009b validated too).
- dafeec80: `ApplicationCommandListCache` (lock-free direct-mapped, 4096 slots, in `TrackingState`) remembers lists
  created by non-overlay callers; a batch holding one is the application's forward (`batchHoldsApplicationList`), for
  the ECL count and the third-party capture trigger. Not cleared by `ClearAll` (a resize keeps the game's lists).
  `FlowThirdPartyCapture.AnOverlayForwardingTheGamesSubmissions...` (stand-in `CEFakeOverlay_ForwardExecuteCommandLists`,
  `FlowGame::SubmitThrough`): CE drew 0/24 before, 24/24 after. ReShade's queue proxy had the same misreading on the
  game's first submissions: `AStartupOverlayModuleDoesNotDelayTheFirstDrawOnTheGamesSwapchain` now expects a draw on
  the first Present.

### 2026-12-03 - Excluded D3D12 recording lost two thirds of its frames at 190 fps (cadence asked twice)

- Evidence: Strange Brigade DX12 + RTSS + Steam on 0.1.7576 (`20261202_152459`). Recording 1 (exclusion active): game
  ~190 fps, but `[Inject Perf] Input` ~60/s, `DupStreak` up to 17 ticks (~140 ms frozen), `PubToIngest` ~3.5 ms.
  Recording 2 (Present-site copies, CSV `capture_us` on every row): 183/183 frames. Hook log: `Pacing capture skip`
  with `until=7..220us`, i.e. 1.6-1.8 ms after the previous charge (minSpacing 1823 us at capture 120 fps).
- Root cause: the clean copy (`MaybeCaptureBeforeThirdPartyOverlayECL`) asks the default cadence gate at the OSD's
  submit; `InitOverlaySyncAndFocusHold` (stage4) asked it again at CE's Present. RTSS spends ~3.5 ms between the two,
  past minSpacing, so the Present-site call re-charged the gate, and the next frame's clean copy (5.2 - 3.5 ms later) was
  skipped. At 140 fps (0.1.7575 validation) the gap stayed above minSpacing, which is why it looked fine.
- d055009b: stage4 no longer asks the gate when `thirdPartyFrameState.preThirdPartyVideoCaptured`. D3D11 (own
  `s_preOverlayGate`), D3D9, Vulkan Present sites already skipped the question for a settled frame.
  `FlowThirdPartyCapture.ASlowOsdStillLeavesEveryFrameInTheRecording` (stand-in `CEFakeOverlay_SetOsdCost` 5500 us of a
  6944 us frame): 1/24 frames before, 24/24 after.
- Vulkan CE-overlay-on-clean-copy assessed, not started: slot images are `TRANSFER_SRC|DST` only, normalized to UNORM, and
  the overlay render pass/pipeline use the swapchain format - needs render-target slots (D3D11 interop textures too), a
  slot-format pipeline variant and a held publication. D3D9/D3D8/OpenGL still need a GPU snapshot target.

### 2026-12-02 - CE's overlay on clean copies beyond D3D12 video; FG routes now exclude third-party overlays

- Ask (after the 0.1.7575 validation): screenshots and the other APIs too; must work with Streamline off, DLSS FG, FSR FG,
  XeFG; no performance overhead; no stutter. A CPU composite of CE's overlay into screenshot pixels was started and
  dropped on the user's word ("everything should stay on gpu").
- 64b8ee3b: `RendererBackend::SetMirrorRenderTargets` (D3D12 DescFree/Texture2D, D3D11, D3D10 backends; up to two held
  copies). D3D11/D3D10 recordings hold the ring slot (`DX11Capture::Handoff::kHeld`), screenshots a render-target texture
  (`dx11_held_clean_capture`); D3D12 screenshots `dx12_held_screenshot.cpp`. `FlowThirdPartyCapture.AScreenshot*`: CE's
  overlay missing from 2/2 screenshots without the hold.
- d25a969b: new `FlowThirdPartyCaptureFG.*` found DLSS FG, FSR-with-callback and XeFG recording the OSD in 80/80 outputs:
  the trigger was off for every runtime-owned route, and those routes capture at CE's Present site below the chain. Fixes:
  `kHoldForPresentSite` + adoption with PostSL metadata; two presenting threads (XeFG presents real frames on the game
  thread, generated on its presenter); per-thread submission count; trigger in FSR's transparent ECL path; protected-FFX
  quiesce instead of the overlay route latch. Stand-in OSD now submits on the chain's own queue (fakes tag it) - an OSD on
  the game queue hit debug error 907 under FG.
- 21171c7c: no-callback FSR stamped each output at its copy inside AMD's composition batch, before AMD's pacing wait, so a
  generated output took the previous real output's time (flow deltas 0/6944 us, also with the exclusion off). Published
  now at the Present that shows it (`DX12_PublishCaptureAtPresent`, no-callback Present branch); all FG routes are tested
  for 0.5-1.5x output spacing.
- Open: Vulkan (slots are imported external-memory images normalized to UNORM: render-pass/pipeline compatibility and
  imported usage are unproven, no Vulkan flow harness), D3D9/D3D8/OpenGL (capture sinks are not render targets: a GPU
  mirror needs a snapshot surface, i.e. one extra copy per recorded frame), DirectDraw (CPU route). No hardware run of any
  of the above yet; D3D11 has no end-to-end automated test (flow host is D3D12-only).
