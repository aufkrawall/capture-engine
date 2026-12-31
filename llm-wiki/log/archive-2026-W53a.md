# llm-wiki Log Archive: 2026-12-27

### 2026-12-27 - Five findings of a review of the commits of 2026-12-27 (branch `fix/december-27-review-findings`)

- All five held against the code. **Written without a build, lint or test run; all of it is still owed, and so is hardware.**
- Inject prewarm opened the output from the warm-up frame's description. It now gets the frame (`VideoFrameSubmissionDesc`), prepares
  encoder and shaders, and opens the output only after `ResolveFrameInput` and `WaitForFrameFence`. `AwaitingFrame`: the next warm-up
  frame is asked. Moving the header write to the first encode was rejected: it costs ~27 ms on a share, in front of tick 1.
- Screenshot requests: number, status and result are one atomic value (`screenshot_request.h`), ABI 95. A first version with a
  `Cancelling` status and ownership through the number still let the hook's completion and its worker write past it. A second one
  let a D3D12 path that had not claimed the request end that of the path that had (`Busy` while its readback ran).
- `SpeakingSwapchain::PublishIfSpeaking` / `Ended(withdraw)`: end plus withdrawal is one step for a publisher. The Vulkan layer had
  the same gap as DXGI (`LayerIPC_SwapchainDestroyed`) and uses the same calls.
- One window, two known sizes: two pictures only if the colours contradict as well, for the captured window and the source alike.
  Size alone (the first version, captured window only) would split a back buffer that a translation scales.
- `SdrWhiteLevel`: an answer counts only for the display selection it was asked under.

### 2026-12-27 - Nine findings of a review of everything since 0.1.7169 (branch `fix/release-review-findings`)

- All nine held against the code. **Written without a build or a test run; both are still owed, and so is hardware.**
- Hook batch: indices into `g_hooks` are held while a batch prepares, so nothing may be erased until its end.
  `DropRecordOfDepartedImageLocked` runs before it. Regression: `FlowInlineHookReload`.
- Recording recovery: an existence check whose error reads as "no" is no check. Opening the spool decides.
- Frame fence: the producer's raw handle value was opened in the encoder's process after a failed duplication. Removed.
- WGC: frames that arrive while the display is asked for its HDR mode wait in the queue (`WaitingFrames`) instead of
  being dropped. The review proposed to keep the newest; all are kept, since the question comes every two seconds.
- Audio stop: a track without a capture of its own is polled while it holds a packet back (`pendingEpochPackets`).
- Renderer reports: one sequence number per window for all games; `DXGI_PRESENT_TEST` is not counted as a present.
- HDR reports: a windowless swapchain matches only by a known size. An unknown size (0) was a wildcard, and so was every
  size below 4096 pixels. Windows of one captured root are still one picture unless their known sizes differ.
- Thumbnail Refresh: `AgentRefusalCode::NotStarted` tells the route to repeat the flag.
- Second review of the WGC part: the first version gave a waiting frame up for any failed copy, also for one the budget
  had refused, judged the frame twice and could not reach the frames of the running callback. See `wgc-capture.md`.

### 2026-12-27 - A reloaded DLL at its old address was never hooked again (overlay gone after HDR on)

- Session `20261227_195808` (0.1.7876, Horizon Zero Dawn Remastered, Streamline replaced by 2.14.16 through the DLL override, 1.x bridge
  inactive). HDR on in the menu recreated the DLSS-G chain with FG off: one draw, then `no exact queue-ownership proof` until FG resumed 7 s later.
- `sl.dlss_g.dll` was loaded, unloaded and loaded again at the same base within 10 ms. `InlineHook` kept the first image's record and
  refused the second (`Identical install request already owned by CE ... live=0`). Without `slHookSwapChainDestroyed`,
  `IsDlssgCreatingSwapchain` knew no plugin, the registry had no presenter for the chain and `ArmStreamlineNormalRender` refused in silence.
  The unload order (GTA) had lost its destroy callback the same way.
- Now the loader notification marks hooked addresses of an unloaded image (`InlineHook::NoteImageUnloaded`, `departed_hook_targets.h`) and
  the next install there drops the old record, for every hook family. It stays when CE's bytes are still live or the entry carries a foreign
  jump: an unload can be reported for an image that stays mapped. Deep hooks still need `ForgetUnloadedDeepHook`.
  The plugin image is remembered apart from its hook, and a refused arming logs `[STREAMLINE NORMAL] not armed`.
  Regression: `FlowDLSSUnloadOrder.ChainsOfAReloadedPluginKeepTheOverlayWhileFrameGenerationIsOff` (failed at frame 1 before the fix).
- **Crash while moving HDR sliders: not on CE's stack.** `HorizonZeroDawnRemastered.exe+0x11F481E`, `call [rax+50h]` with rax=0:
  `ID3D12Resource::GetDesc` on the HUD-less texture in the game's own tag list, already freed. The recorded stack has no CE frame and reaches the
  thread start; CE holds no reference on 2.x tags. Whether the replaced Streamline files play a part is open.
- CE wrote no dump: the game's crash reporter calls `ExitProcess(0)`. Exit code 0 now counts when the thread is inside Windows'
  `UnhandledExceptionFilter`; a catch block that ends in exit(0) still does not.
- Confirmed on hardware here: `slReflexSetMarker` latency (`source=Reflex/PCL markers`, 37.6 ms). The overlay and dump fixes: **no hardware run yet.**

### 2026-12-27 - Horizon Zero Dawn Remastered: overlay gone after DLSS FG off, latency only estimated

- Session `dlssfgdisappear` (0.1.7874, Streamline 2.2.1, Steam overlay). Both were CE's bugs.
- **Overlay:** 24 s after DLSS FG off the game dropped its chain, unloaded DLSS-G (`not-deferred reason=no-live-chain`) and created
  the next chain through `sl.interposer.dll` on a new queue. CE took the interposer on the stack for a Streamline handoff. The
  presenter registry rightly said `application`, so `ArmStreamlineNormalRender` refused it: one prewarmed draw, then `no exact
  queue-ownership proof` on every Present. Now `IsGameSwapchainCreatePassedOnByStreamline` (DLSS-G unloaded, its plugin not on the
  stack, no FidelityFX creator) makes such a create the game's, and the normal return after an explicit DLSS OFF handles it.
  Regression: `FlowDLSSUnloadOrder.TheGamesChainAfterTheUnloadKeepsTheOverlay`.
- **Latency:** `slPCLSetMarker` does not exist in 2.2.1 (result 31); the game asked for `slReflexSetMarker`, which CE only logged as
  unhandled. Regression: `FlowDLSS.Markers*`.
- Found on the way: `NvAPI_D3D_GetLatency` held 64 valid frames all along, in Unix-epoch microseconds. Its newest marker was 7 to
  52 ms ahead of the log clock in four sessions, so converting it with the system time would give wrong latencies. The probe line
  now says `qpcClock=`. Open: games that send markers to NVAPI directly need `NvAPI_D3D_SetLatencyMarker` observed instead.
- **No hardware run yet.**
