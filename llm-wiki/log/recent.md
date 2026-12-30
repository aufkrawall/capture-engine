# llm-wiki Log

### 2026-12-30 - GPU power missing on a GTX 1050 Ti; the library's NVIDIA update is expensive

- Tester log `20261230_111849`: NVML refuses power and the library asks NVML too, while RTSS uses NVAPI's power monitor. That is now CE's fallback; unconfirmed on his card.
- One wanted GPU value ran all of the library's driver calls every second. Single NVIDIA cards are now read natively, only what is switched on:
  `overlay-host-telemetry.md`, "NVIDIA values without the library". RTX 50 hotspot without the library's GPU part is untested on hardware.

### 2026-12-30 - Dead Space (2023) crashes 7 s after launch: cause open, no fix made

- Tester session `20261230_185427` (0.1.7170, DX12, Streamline 1.x, Steam overlay and RTSS loaded): access violation in the game's job thread
  at `Dead Space.exe+0x13EBC2C`, about 1.4 s after the first Present. No CE frame in the unwound chain. The module loads on that thread at
  18:54:43.87 are later than the fault (`ageMs=2157` at 45.601), so they are its aftermath.
- Decoded from the dump: `field = layout + 0x20 + id * 32` with `id=0xFAE30526`. The layout is `JointModifySet`, whose ids are 0-15. The lookup is right,
  its input is garbage. The caller (`+0x1051BC4C`) lies in the executable's 320 MB RWX `.00cfg` section, which is the copy protection's code.
- Not shown to be CE: the difference to a valid id matches no add/sub/xor of original and patched bytes of the 38 logged inline-hook entries.
  Not ruled out: CE's 15 import-table patches in the executable's `.sxdata` (`RVA 0x19F1A000`), `ntdll` fatal/`LdrLoadDll` inline hooks, combinations of values, RTSS, Steam, or the game alone.
- Diagnostic fixes landed: `FaultNeighborhoodCollector::Collect` now preserves `RSP`-proximity order (`ExtractStackCandidatePointers` in `common/crash/fault_neighborhood_policy.h`) so immediate callers like `[rsp+0x28]` are not evicted by lower-address outer frames; added opt-in zero-overhead `hook_diag_isolate.txt` / `CE_HOOK_ISOLATE` (`hook/runtime/hook_diag_isolate*.h`) with `safe_probe`, `minimal_dx12`, and `dormant` presets for one-build tester bisection.
- Next: tester run with `Dead Space.exe: safe_probe` (and `dormant` if it still crashes), plus baseline check with CE closed / without RTSS. Do not alter default hooking before that.

### 2026-12-30 - Settings for the local cache

- `[Output] local_cache` / `local_cache_dir` with Web UI rows. The switch covers a slow destination only; a lost one is always bridged. A spool
  outside the usual folder leaves a note for recovery: `recording-output-paths.md`, "Slow and lost destinations". Pending on hardware.

### 2026-12-30 - A network share that stalled for nine minutes ruined a recording

- `20261230_040042` r0002: 30% repeats, 20.5 s behind, encoder idle. The spool only started when a write failed. Now the destination has its
  own thread, 64 MB of memory and then the local spool, which is emptied while recording: `recording-output-paths.md`, "Slow and lost destinations".
- The byte budget dropped 95% of the fresh frames and saved 10% of the bytes, because VBR spent them on the rest. It now lowers
  the bitrate and keeps every frame (user decision), and capacity is an average: `cfr-capture-sync.md`, "Mux writer byte budget". Pending on hardware.

### 2026-12-30 - NVENC VBR no longer saves up quiet parts without limit

- Fortnite session `20261230_015641` was healthy, but 128 s of black were followed by 4.5 minutes at 195 of 200 Mbps (average 125).
  NVENC balances the average over the whole session; same with all three codecs. Details: `nvenc-bitrate-reserve.md`.
- `EncoderBitrateReserve` and FFmpeg patch 0013: a new start of the rate control at a due keyframe. A first version that lowered the
  average starved the first frames of the next scene and was dropped. Game run on 0.1.7887 good; AMF and Quick Sync not looked at.

### 2026-12-28 - Sensor library refused when marked as downloaded

- Tester (0.1.7169 portable, GTX 1050 Ti, Windows 10): no CPU temperature/power, GPU power/voltage. `sensors.log`: `Bridge reported
  LibraryLoadFailed`, exit code 2, 0.5 s after launch, elevated. The log had no error code, so the mark is the likely cause, not a
  proven one; a marked copy reproduces it (`0x80131515`).
- Fixed: `Assembly.UnsafeLoadFrom`, and the token carries the exception's HRESULT (`overlay-host-telemetry.md`).
- That card also refuses NVML's power query (`metrics=0xc2`). LibreHardwareMonitor asks the same call, so GPU power probably stays blank.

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

### 2026-12-26 - Second review of PR 25: checked first, used later

- Reviewed at `d13950493`. All P0 points hold, most of the others too. Rules are in `recording-output-paths.md`, `screenshots.md` and
  `wgc-capture.md`. What went wrong, nearly always the same way:
- The source was read, the frame admitted, and whoever was the source by then was held for the recording.
- The screen capture that stood by was prepared for a game and never compared with it again.
- The Vulkan layer asked "are the textures in place mine?" and cleared two flags that could be another game's by then.
- State of a Vulkan process (generation, size, adapter) stood for one of its devices. Found on the way: a second window of the
  same game was recorded in turn with it, and two Vulkan games nobody followed would have taken the place from each other with
  every Present.
- Colour, window and size of a report were three stores. The display was asked about when a frame arrived, not when it was presented.
- Left out: tying DXGI's report to the result of its Present (at most one Present early, and wrappers have other identities; the
  reason given before, "a failure means a lost device", was wrong), switching to the screen once the file is open, D3D12 keeping the
  state of a replaced chain in the same window (deliberate for frame generation).
- **No hardware run yet.**

### 2026-12-26 - Review of PR 25: who writes was settled, what is written was not one step

- Reviewed at `1fe0e3677`. All four main points hold, most smaller ones too. Rules are in `recording-output-paths.md`, `screenshots.md` and `wgc-capture.md`.
  What went wrong:
- The right to write was asked for and then used without being held: texture and fence handles went out before the ring was taken.
- Three flags written by two threads described one decision (game or screen capture), so both could win, and a frame that settled it was thrown away.
- A format was normalized for the texture and not for its description (A2R10G10B10 went out as `DXGI_FORMAT_UNKNOWN`). Two copies of the mapping expected
  the caller to do it.
- "Windows did not answer" was still SDR in the screen capture, and a display's answer was kept for the process instead of the display.
- Found on the way: a second hooked game that attached during a recording took the source away and the recording stood still; two of three writers of D3D12's
  HDR state stored an unknown 10-bit chain as SDR; `useEncoderTextures` of one game stayed set for the next, whose fence media then looked for in the wrong place.
- Left out: switching to the screen capture once the file is open (the encoder is bound to the game's device), a monitor stamped on every frame (it is read
  within milliseconds of the frame), moving DXGI's report behind the Present (it repeats with every Present). The monitor came with the next review.
- **No hardware run yet.**

### 2026-12-26 - Second audit of HDR and source tracking: the colours were right per game, their transport was not

- Checked finding by finding against `ca7288279`; nearly all hold. Rules are in `recording-output-paths.md`, `screenshots.md` and `wgc-capture.md`. What went wrong:
- One ring, one screenshot request and one set of width/format/LUID fields for all hooked games, and each hook acted on "a recording is running" instead of
  "I am recorded".
- Two observers of one process (DXGI and the Vulkan layer) shared one value.
- State of the process was used for one of its swapchains: D3D11 capture, D3D12's HDR cache, Vulkan's first swapchain of a Present.
- "Windows did not answer" was stored as SDR.
- Found on the way: the D3D11 capture held a reference on the game's swapchain, and CAS/RCAS clamped undeclared FP16 at SDR white on the screen itself.
- Left out: reports of failed Presents (harmless now that frames carry their colour), HLG and other Vulkan HDR spaces, HDR through NVAPI/AGS, studio-range PQ,
  the two-second hold after a game leaves HDR (it keeps mode switches from flickering), HDR calibration of games CE is not hooked into. Desktop duplication
  needs no label per frame: on an HDR display it negotiates FP16 only and checks the first frame.
- A 10-bit swapchain whose creation CE did not see now counts as undeclared, no longer as certain SDR. **No hardware run yet.**

### 2026-12-26 - FSR FG: CE's overlay above Steam, RTSS, ReShade and others

- Those overlays draw inside the Present of the swapchain AMD presents, so everything CE added to AMD's composition ended up below them. CE's list
  is still recorded at the composition, but submitted at that output's Present while such an overlay draws. Rules, routes and what to check on
  hardware: `dx12-overlay-third-party-coexistence.md`. **No hardware run yet.**
- Rejected: drawing always at the Present (an extra submission on AMD's queue without any need), recording at the Present (a failure there shows an
  output without the overlay), and the deep-body composite disabled since September (removed; it handed over between two renderers).
- Read in FidelityFX SDK 1.1.4's `FrameInterpolationSwapChainDX12`: with frame generation disabled the presenter thread is joined, one list runs on
  the present queue and the real Present follows on the game's thread. That is what makes the paused state safe to wait in.
- Found by the new pixel scenarios: with recordings that leave other overlays out, CE stayed below them on the callback route all the time; chains
  AMD creates during the protected startup had no destruction witness; a graph check fails after quick pauses with or without other overlays.

### 2026-12-26 - Tester report: Gothic II with a path-tracing mod (32-bit game, wrapper DLLs, RTSS running)

- Session on 0.1.7169, RX 9070 XT, 240 Hz VRR. Five things, all changed in code, **no hardware run yet**:
- The Web UI showed a red error for a few seconds and could not add games: one slow thumbnail blocked the desktop-user agent until it was
  given up. Thumbnails are built in the background now, and errors stay until they are closed.
- No overlay until the game was restarted: CE waited for a `DirectDrawCreateEx` the running game had made already (`directdraw-late-attach.md`).
- No frame time graph: the display reported nothing for the game's process, and the graph showed display times only. It falls back to Present
  times after two seconds, and the sensors look for a child process that does the presenting (`display-timing-split-renderer.md`).
- Half the frame rate with FSR 4 frame generation: the hook sees the game's own frames only. The rate of the separate renderer gives the factor.
- **Inferred, not proven:** that this mod draws in a second process. The evidence is a 32-bit game with no FSR module and no DXGI swapchain of
  its own. The next session's `[ChildInject] The game started ...` and `[DisplayTiming] PID ... presents nothing itself` lines decide it, and
  only then is attaching the overlay to that process worth building.

### 2026-12-26 - Review of the HDR branch: five findings, all hold, all fixed

- Reviewed at `05bcab362` (PR 24), checked against the source one by one. Rules are in `recording-output-paths.md` and `screenshots.md`; what went wrong:
- A field with another job answered an ownership question: the adapter's PID, rewritten by every hooked game's metrics thread, for "whose textures are these".
- A throttle was used up before it was known whether there was anything to look at, so the first FP16 frame opened its file as SDR.
- Calls were counted where Presents were meant: capture and overlay report the same one.
- State was read when a frame was published instead of when it was copied. Found on the way: D3D11's snapshot in front of a third-party overlay copied before
  anybody had reported that frame's colour.
- The fallback behind a failed screenshot retake kept the assumption the retake was there to avoid.
- Tests cover each of them; **no hardware run yet**.

### 2026-12-26 - HDR state across several games, late attaches and Windows switches

- An audit of what CE believes about HDR found nine weaknesses; a scratch program over the real headers reproduced six. All fixed on the branch `hdr-state-tracking`:
  one shared field for "who presents HDR" (`recording-output-paths.md`), colour spaces set while CE was closed, FP16 without a declaration and
  a missing `SetColorSpace1` hook taken for certainty (`screenshots.md`), recordings that ended at every HDR switch, the two-second look at
  the display (`wgc-capture.md`), and screenshots that judged the primary display.
- Left alone on purpose: Vulkan HLG and other HDR spaces, HDR through NVAPI/AGS (no swapchain shows it to CE), and following the user between several
  running games while the source is alive. **No hardware run yet**; the tests use WARP, fakes and the shared memory itself.

### 2026-12-26 - Automatic bit depth is 8-bit where the encoder has no 10-bit mode

- With `bit_depth=auto` a 10-bit SDR source always asked for 10-bit, and WMF, H.264 on AMF/Quick Sync, AMF's quality rate controls and older GeForce
  cards with H.264 failed the start. One policy and one probe answer it now (`encoder-auto-selection.md`). Checked by real recordings through WMF and
  NVENC on the RTX 5070 with synthetic pictures; the AMD and Intel paths and an older GeForce card only by their rules, and no game was recorded.

### 2026-12-26 - The Web UI offered what the chosen encoder refuses: rate controls, 10-bit and HDR

- All nine rate controls were listed for every encoder; ICQ with NVENC failed the start, and `auto` passed over NVENC for WMF. The same held for
  10-bit and HDR with WMF, with H.264 on AMD and Intel (HDR: any H.264), and with AMF's pre-analysis rate controls. The layout now states the limits and
  a test holds them against the media engine (`webui-settings-fields.md`). Checked in the browser suite, not in a recording.

### 2026-12-26 - An outside review with 15 findings: all of them hold, all are fixed

- Reviewed at `11a08b363`, checked against the source one by one, fixed in `a44e71c7a..5e12d8a94`. Everything is covered by tests on simulated devices, WARP and
  FFmpeg's own readers; **no recording of a real game was made**. The rules are in the topic pages, here only what went wrong:
- Recovery (`recording-output-paths.md`): a failed read counted as the end of the file, so the truncated copy was published and the original deleted.
- Lost wakeups (`code-structure.md`): the first-frame audio reset, `VideoEncoder::Stop` and, found on the way, the removal of the FSR proxy-present hook.
- Audio (`multi-audio-capture.md`): a mono source stayed silent after a device change; audio-only tracks of different sample rates had different lengths;
  an audio-only start without a capture reported success; the packet a recording starts in was dropped; a stop could miss the last packets; ingest and pull
  shared plain variables.
- GPU: the D3D12 prerender limit waited for a refused marker (`frame-pacing-and-limiter.md`); a stale event passed for a finished frame, and a frame
  whose fence could not be opened was read without one (`cfr-capture-sync.md`); two FSR substitutes shared one state (`frame-generation/guardrails.md`).
- Replay (`replay-buffer.md`): compressed audio played 6 to 35 ms late in every container. The tests had only compared lengths.
- Found while testing: two Opus tracks shorter than one packet cannot be cut exactly, an FFmpeg limit (start and end skip in one packet); left alone.
