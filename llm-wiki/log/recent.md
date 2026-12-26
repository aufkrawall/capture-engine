# llm-wiki Log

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

### 2026-12-25 - Tests pass or fail the same on a busy computer and in a deeper folder

- Three release runs failed on tests alone; the fourth published v0.1.7169. First, three tests whose names were part of their temporary folder passed MAX_PATH in the runner's workspace
  (`tests/running_test_folder.h`, `UNIT_TEST_TEMP_LENGTH`). Then a stress test of another project took every core, and six FG flow scenarios ran into 300 s
  of wall time. Last, four logger tests read a log before its writer thread had written the end of it (`tests/test_logger_role.cpp`).
- Flow scenarios are now judged by processor time (`tools/process_progress.py`): hung after 330 s with less than 1 s of work, looping after 900 s of work.
- Waits for something that has to happen share one hang limit (`tests/hang_limit.h`, `tools/tests/hang_limit.py`) in place of 3 to 30 s each. Waits that
  are meant to expire keep their own number.
- `tools/run_under_load.py` runs a command with two busy processes per logical processor.

### 2026-12-25 - Everything on current releases: MSYS2 with LLVM 23, FFmpeg's dependencies, Streamline, FidelityFX, CI

- 218 MSYS2 packages updated (LLVM 22.1.8 -> 23.1.8, mingw-w64 r302 -> r777, gtest 1.18, Vulkan headers 1.4.370); dependency closure and FFmpeg rebuilt from source.
- Three things broke, all with an upstream answer: libvpl's `wcscpy_s` macro and the split `libc++-runtime` package (`build.py.md`, dependency closure), and
  FFmpeg's use of `VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME` (FFmpeg patch 0012, from the 9.1 branch).
- libc++ 23 includes less of itself: `std::abs`, `std::clamp`, `std::system_error`, `std::array` and `std::back_inserter` now need their own header.
- clang 23 found a real bug: `RunElevatedSetupRole` gave ShellExecute an `lpDirectory` that pointed into a destroyed temporary path.
- The FG SDK step kept old headers and DLLs whatever the pin said; `staged_sdks.json` fixes that. Streamline 2.11.1 -> 2.14.16, FidelityFX 2.2 -> 2.4 (the
  signed DLLs come out of the source archive, there is no prebuilt package any more). The test apps compile against both; no hardware run yet.
- Lint: 154 accepted findings reduced to what is wrong or deliberate (`tools/clang_tidy_baseline.json`). The compiler now checks the hook's log format strings;
  that found a crash in the DirectDraw presentation summary (`regression-testing-and-logging.md`).
- Deliberately older: libvpl 2.17.0 (no MSYS2 source package for 2.18.0 yet), FidelityFX 1.1.4 for Vulkan (another API since), the shader headers in
  `external/fidelityfx` (licence), nv-codec-headers (the encoder API equals the 13.1.15.0 release; later commits only add NVML and CUDA functions).

### 2026-12-25 - The hotspot of GeForce RTX 50 cards, through PawnIO's NVIDIA module

- "NVIDIA dropped the hotspot on RTX 50" was only true for NVAPI. The registers are still there; HWMonitor, HWiNFO and AIDA64 read them since summer 2026.
- Read on the RTX 5070 (driver 621.47, PawnIO 2.2.0) with a stand-alone probe first, then built into the bridge. Mechanism, channels and numbers:
  `overlay-rendering.md`, "GPU hotspot and memory temperature".
- Open: a reading under load, the elevation service path of an installed build, several NVIDIA GPUs.

### 2026-12-24 - Split encoding: engine count in the log, tests beside CE's own QP map and B-frame order

- Question: can split encoding be expected to work with CE's own lookahead, AQ and B-frame order on a card with several NVENC engines? Nothing documented
  speaks against it, nothing confirms it, and the RTX 5070 has one engine (`nvenc-encoding.md`, "Split encoding beside CE's own work").
- **Not compiled or run when committed**, at the user's request. The next tests-only run has to show `NvencEnginesTest.*`, `NvencQpDeltaMapTest.*` and
  `NvencPictureOrderTest.*` passing; then someone with a 4090 or 5090 can run the same three suites for the real answer.
- Hardware run of 0.1.7823 (session `20261224_190903`), good GPU state: Heroes of the Storm by injection 185,408 of 185,408 frames and Fortnite by dxgi_dup
  148,675 of 148,675, 4K120 AV1 P3 with everything on, `convWait` at most 9.7 and 22.0 ms, `blocked=0`, 0 searches failed, every frame with CE's QP map.
- Heroes itself takes 27-33 ms for one frame every 88.7 s during a match (16 times in a row, slowly growing), 2-3 repeats each. Nothing CE logs has that period and
  its own part of those frames is 0.2 ms, so most likely the game; a match without CE would prove it.

### 2026-12-24 - An outside review of three days' commits (`bdf6b6e9..60ecda9d`), checked claim by claim

- True and fixed: a warning per reordered packet with H.264/HEVC B-frames (`PacketOrderCheck` in `mux_invariants.h`), opaque layered windows taken for
  see-through (`IsSeeThroughWindow`), the motion search given up for every later `encoder=auto` candidate, a thumbnail that failed while Refresh was
  pressed; guards in `NvencMotionSearch`, `GpuTurnMonitor`, `platform_setup.js` and `life_sign.py`.
- `aq_strength` in `custom_options`: the claim that FFmpeg accepts both spellings is wrong. It ignored the underscore ones; CE rewrites them now.
- **Wrong, do not "fix":** `VirtualDesktopWatch` sign-extends the window handle on purpose, that is Windows' documented way back from 32 bits (a test pins it).
- **Wrong, would break streams:** clearing `hidden_data_size` in `ff_nvenc_encode_flush` (patch 0011). A flush leaves finished outputs queued, and the
  hidden AV1 frames belong to the next shown one among them. `outputDuration` is the wrapper's own index handed back by NVENC; FFmpeg's
  `nvenc_retrieve_frame_data` does not check it either. A surface lost when NVENC refuses a picture is upstream behaviour.

### 2026-12-24 - Review of three days' commits (`3a647273^..b7c16653`): five fixes

- **Lossless was not lossless** with CE's own AQ, lookahead or first pass, and NVENC's own AQ does not open there; AQ is left out (`nvenc-encoding.md`, "Own adaptive quantization").
- `aq-strength` in `custom_options` had no effect beside CE's own spatial AQ. It asks for NVENC's now.
- The motion search could take the last NVENC session the driver allows, and the recording failed; the open is tried once more without it. Tested with an
  encoder that never opens, not with the real limit.
- Library: Refresh could not retry a file remembered as having no picture; `limit` counted an HDR and SDR pair as two items.

### 2026-12-24 - Review of the day's commits: two rules that did not hold

- `GpuTurnMonitor`: windows that cannot be judged did not end a row, so two slow scenes minutes apart could give the lasting restart advice. They end it now.
- `EncoderFirstPass::Init()` ignored a warm-up in which no motion search worked; the recording then had neither CE's nor NVENC's first pass and lookahead. It fails now, and NVENC's take over. Tested with a stand-in for the driver (`MotionSearch`), not on a card that refuses.

### 2026-12-24 - CE notices the bad GPU state while recording; a stand-alone reproduction

- `GpuTurnMonitor` judges CE's own conversions, logs `[GpuTurns]` and has the overlay advise a restart, with HAGS on an NVIDIA card only (`performance-priority.md`, "The bad GPU state").
- It judges recordings with repeats only: a game as fast as the recording has one conversion and one turn per frame in any state.
- `QueryHags` moved out of `windows_gpu_scheduling.cpp` into `common/platform/hags_query.*`, so mediaengine can ask without a DXGI import for the hook.
- Home shows the finding until the PC restarts (API 2.5, shared memory 86): `StuckGpuScheduling` keeps it in a volatile registry key.
- `hags-kill-repro` (own repository) kills a GPU-filling child process and measures with a D3D11 probe. A D3D12 probe called the good state bad: a D3D12 direct queue gets one turn per game frame in both.
- **Pending on hardware:** the detection in the real bad state, and the reproduction with HAGS on. Both need the user's explicit yes.

### 2026-12-24 - What starts the bad GPU state, and a crash of the PC while testing it

- Killing a program that fills the GPU can start the state (3 of 12 kills with HAGS on, 0 of 60 with it off), also at stock clocks without the tuning tool or CE running; a turn in it is 1.5-2 ms of GPU time (`performance-priority.md`, "The bad GPU state").
- It affects a whole recording, not only the start: beside 30 game fps CE loses nothing and NVENC's own work 1693 of 2400 frames; beside 15 fps CE loses frames too (`nvenc-encoding.md`).
- The tests ended in bugcheck 0x119 after a GPU firmware reset. No more of them on this PC without the user's explicit yes.
- **Next, without any load on the GPU:** less GPU time per frame for CE's conversion and block statistics.

### 2026-12-24 - NVENC's motion search in place of the small encode

- Question: why is CE's lookahead limited to RTX 40 and newer? Because it took NVENC's block statistics. NVENC's motion-search mode, there since Maxwell, gives the same costs without an encode, so lookahead and `qres` now run on it on every card, with one extra session at half the encoder cost (`nvenc-encoding.md`, "Own lookahead" and "Multi-pass and the own first pass").
- FFmpeg patches 0012 and 0013 are gone; `NvencMotionSearch` talks to the driver itself.
- A restart brought the good GPU state back. There the two-second pause is rare: 1 of 21 starts with the relative priority, 0 of 21 with the absolute one.
- **Pending on hardware:** any NVIDIA card but the RTX 5070; a game recording.

### 2026-12-23 - Two-second pauses, the first pass's start, and a lookahead of CE's own

- **Two-second pauses:** next to a full GPU the scheduler can leave CE's conversions alone for 2.0 s. An absolute GPU priority of 15 for the capture and conversion devices prevents it (0 of 41 starts against 42 of 86); a new D3D11 device with one submit ends one that has begun (`performance-priority.md`).
- **The first pass lost up to a quarter of the frames in the first seconds beside a very slow game:** NVENC takes a turn on the 3D engine for a texture's first encode. Opening such a texture on CE's device meanwhile held up the capture thread for up to 98 ms. All small textures are opened and encoded once at the start now (`nvenc-encoding.md`, "Multi-pass and the own first pass").
- **Own lookahead** from the first pass's block costs (FFmpeg patch 0013, RTX 40 and newer): 4 frames instead of 20 in video memory, +0.1 dB where NVENC's gained nothing, no frames lost at 15 game fps (`nvenc-encoding.md`, "Own lookahead").
- The bad scheduling state came back and everything was measured in it: B-frames, both AQ and qres lose 398 of 600 frames with NVENC's own work and none with CE's beside a 30 fps load.
- **Pending on hardware:** a game recording with these settings; after a PC restart, whether killing a program that keeps the GPU busy switches the state; an NVIDIA card before RTX 40.

### 2026-12-23 - B-frames, temporal AQ and qres multi-pass without a GPU turn for NVENC

- Question: can what still made NVENC wait for the 3D engine on every frame be fixed, whatever it gains in quality? All three can (`nvenc-encoding.md`: "Own B-frame order", "Own adaptive quantization", "Multi-pass and the own first pass").
- Built: B-frame order in the FFmpeg wrapper (patch 0011, same bytes as NVENC's), temporal AQ from a frame difference in the block shader, a small first pass in a second NVENC session (patch 0012). For AV1, HEVC and H.264; nothing in it needs a certain GPU generation, but only an RTX 5070 was available.
- **Rejected by measurement:** NVENC's block statistics as the source of temporal AQ (RTX 40 and newer only, no better than the shader), a frame's complexity from the shader alone (bitrate peaks x1.26 instead of x1.13), a first pass for repeats (-0.7 dB) and qres with CQ (no effect).
- Fixed on the way: every HEVC and H.264 recording with B-frames was reported as degraded (`PresentationGapMeter`).
- **Pending on hardware:** a game recording with these settings, above all in the bad scheduling state; an older NVIDIA card.

### 2026-12-23 - The privacy check no longer waits for the shell on the capture thread

- Fortnite over dxgi_dup stalled while it loaded: the virtual-desktop question of `black_when_no_fullscreen_focus` was asked per frame. `VirtualDesktopWatch` asks on its own thread now (`wgc-capture.md`, "Fullscreen-focus privacy blackout").
- The encoder was not the cause: its queue filled from the bursts after each stall (`nvenc-encoding.md`).
- First Fortnite run with it (`20261223_180303`): no stall while recording, one answer of 336 ms absorbed. **Pending on hardware:** the same with the CPU full (this run averaged 30-52%, the stalls came at 80-99.5%).

### 2026-12-23 - GPU hotspot and VRAM temperature as opt-in overlay sensors (ABI 85)

- `gpu_hotspot_temperature` and `gpu_memory_temperature`, off by default, in config.ini and on the Web UI's Sensors page; also in benchmark reports. Sources, names per vendor and the RTX 50 gap: `overlay-rendering.md`, "GPU hotspot and memory temperature".
- The metric order's member and selector tables now exist once (`sensor_plugin.h`) instead of in seven lists.
- **Pending on hardware:** the row in a game, the elevation service path in an installed build, and any Radeon.

### 2026-12-23 - The tray menu's setup items in the Web UI; B-frames without "Advanced"

- Autostart, administrator privileges, the elevation service and PawnIO are on Settings -> Hotkeys and startup and in the first-run wizard, which used to send people to the tray (`elevation-and-startup.md`, "The Web UI's setup rows"). `Video.b_frames` and the NVENC/AMF `b_ref_mode` rows are basic now; `Streaming.b_frames` stays advanced.
- Verified over a scripted runtime in a browser (`test_8o2`, `test_8b`) and by route tests. **Pending on hardware:** each row once in an installed build, above all where the permission window appears while the browser is in front.

### 2026-12-23 - The Library's caching: pictures at the tile's size, a grid that keeps its tiles, every file listed

- Question: does a new capture make the gallery index or picture old files again? It never did (`webui-library.md`, "The listing"), but the page rebuilt every tile, and the picture cache held what the shell answered instead of what was asked for (`webui-agent.md`, thumbnail section, with the measured sizes).
- Built (setup 0.1.7808, closing gate passed): scaling and JPEG in the agent (a detailed 4K screenshot: 19 KB), a memory for files without a picture, versioned browser caching, look-ahead in the full-size view, `js/library_grid.js`, pages of 255 entries and up to 10,000 files. Browser steps `test_8g2`..`8g4`.
- **Pending on a real library:** the first Library visit rebuilds the pictures once (the old entries are removed); check their sharpness on a scaled display and how a folder with thousands of files on the NAS behaves. A screenshot of tens of MB was not tried in a browser.
