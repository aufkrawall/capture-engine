# llm-wiki Log Archive: 2026-12-26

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
