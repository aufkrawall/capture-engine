# llm-wiki Log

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

### 2026-12-22 - NVENC beside a game that fills the GPU: encoder thread, own spatial AQ, single-pass `auto`

- Question: why do AQ, multi-pass, lookahead and B-frames starve NVENC? Because some need a GPU turn per frame, and a full GPU grants as little as one per game frame. Table, locks and design: `nvenc-encoding.md` ("A game that fills the GPU").
- Built: the encoder thread with an elastic queue, spatial AQ computed by CE and handed over as a QP map (FFmpeg patch 0010), `multipass=auto` as a single pass, Web UI notes with the measured facts.
- **Planned and rejected by measurement:** B-frames switching lookahead on (no effect; the number of B-frames decides), and a GPU warm-up before the first frame (CE has no such hang).
- **Validated 2026-12-23 in the good scheduling state only:** two Strange Brigade recordings with every option on, no frame lost; the old code would have coped too (`nvenc-encoding.md`). **Pending on hardware:** a game recording while the PC is in the bad state.
- **Open:** what puts the PC into the "one turn per game frame" state (a restart lies between the last bad and the first good probe, cause not proven).

### 2026-12-22 - Review of that day's 15 commits: the HDR flag and four small points

- **The shared HDR flag outlived its game (ABI 84, `recording-output-paths.md`):** nobody cleared it, and D3D8/9, DirectDraw and OpenGL never write it, so such a game was HDR after an HDR one. It now holds the process that presents HDR. The Vulkan layer wrote it only with a new swapchain; a CE restarted beside a running HDR Vulkan game took it for SDR. The new calibration of screen grabs and WGC screenshots relies on this flag, so the old fault had become visible in more places.
- `capture_method=auto` knew the HDR game only on the explicit WGC path; the WGC fallback after a failed hook request does now too (`screenshots.md`). The `[SDR Metadata]` line says `header=kept-from-encoder` when the header could not be rewritten.
- Found by reading, no session log. **Pending on hardware:** record and photograph a D3D9 or OpenGL game after an HDR game without restarting CE; restart CE beside a running HDR Vulkan game, then record its monitor in SDR (`content=absolute-HDR`).
- **Known, left alone:** a program source whose delay is set by hand still slides by the difference of two outputs (8 ms in the test world) when its renewed stream is timed against the other one. It takes both outputs playing the same sound and a stream 30 ms late, and "a delay from the settings stays whatever the output" (`multi-audio-capture.md`) is the documented rule.

### 2026-12-22 - Second part of that review (the commits not read before): five fixes

- Audio (`multi-audio-capture.md`): a program given by path, or heard through a child process, was never found on its output; a renewed stream timed against another output moved the track. The runtime did not flush its logs before a crash dump (`regression-testing-and-logging.md`). `slSetTag` cadence stayed with a viewport that was gone. The help said that system audio always replaces a game's own source in a stream; it only does while the game plays on a recorded output.
- Found by reading, no session log. The regression tests of the renewal and of the viewport fail on the old code. **Pending on hardware:** a game added with "Match full path" that plays on an output other than the default, recorded and streamed; `[ProgramAudio] ...: the volume mixer has it playing on N output(s)` has to say 1 or more.

### 2026-12-22 - Review of the commits of 2026-12-17..22: four fixes

- Forced-SDR video of scRGB sources had missed the screenshot fixes of `48139c0d`/`37d95bb2` (`recording-output-paths.md`); SDR recordings depended on a colour-header rewrite (`hardware-encoding.md`); jitter inside a burst cleared the measured arrival rate (`cfr-capture-sync.md`); a screenshot asked for the foreground window after the capture (`screenshots.md`). Found by reading, no session log; no hardware run yet.
- **Known, left alone:** a game thread that dies between reserving and committing a log-ring slot blocks the ring until it is full (at most 128 lines, then the hook writes files itself). The window is about a microsecond, and naming the slot's owner needs a shared-memory ABI change.

### 2026-12-22 - Session `20261222_091900` (Witcher 3 DX12 HDR10 `0.1.7798`): fixed WGC HDR-to-SDR screenshot darkening vs inject capture

- **WGC screenshots darker than inject (`s1` hook vs `s4` `wgc_monitor` vs `s7` `wgc_window`):** hook HDR10 logged `white=203.0-nit peak=1000.0-nit (frameMax=10000.0 p999=582.3)`, whereas `wgc_monitor` and `wgc_window` of the same scene logged `Windows SDR white level: raw=5000 nits=400.0` and `white=400.0-nit peak=1600.0-nit (p999=639.7 / 629.7)`. DWM only scales SDR windows by the Windows SDR brightness slider and passes HDR swapchains through in absolute nits (1.0 scRGB = 80 nits), so keeping `white=400` and inflating `peak=400*4=1600` underexposed WGC HDR screenshots by ~26–32 sRGB levels across midtones and highlights (and would overexpose at an 80-nit slider).
- **Fix:** Extended `common/graphics/hdr_tonemap_policy.h` with `SelectScreenshotToneMapParams` returning both `{whiteNits, peakNits}`: DWM scRGB captures (`ScreenshotHdrCalibration::DwmComposedAuto`) keep pure-SDR desktop frames (`p99.9 <= sdrWhite * 1.05`) at exact 1:1 `white = peak = sdrWhite`, blend both white and peak smoothly across `(1.05 * sdrWhite, 1.05 * sdrWhite + min(0.45 * sdrWhite, 100))`, and switch to BT.2408 `203-nit` white / `max(1000, p99.9)` peak once `p99.9` proves HDR content. Direct hook HDR swapchains (HDR10 PQ and native scRGB) and WGC captures targeting an active injected HDR game (`captureengine/media/screenshot.cpp`) pass `ScreenshotHdrCalibration::AbsoluteHdr` so dark HDR caves (`p99.9 < sdrWhite`) also match inject HDR10. Added `sdrSlider=` and `mode=` to `[Screenshot] HDR->SDR conversion` logs and regression coverage in `tests/test_hdr_tonemap_parity.cpp` (`WgcScRgbHdrScreenshotMatchesInjectHdr10AcrossWindowsSdrSliders`) (`screenshots.md`). Live hardware retest pending.

### 2026-12-21 - Session `20261221_161251` (Witcher 3 DX12 HDR10 `0.1.7789`): fixed overexposed HDR-to-SDR tone mapping for screenshots and forced-SDR video

- **Overexposed SDR `.png` vs native HDR `.avif` (`screenshot_20261221T154614560Z_p16724_s7`):** AVIF pixels were clean HDR10 (`p50=51 nits`, sky `156 nits` lum / `267 nits` B, hair `185–413 nits`, sand `251–516 nits`, peak `1242 nits`), with 38.1% of pixels above the 88.5-nit BT.2390 knee and 27.0% above 203 nits. `b75e6fb4`'s `ToneMapBt2390Nits(dst=203, src=1000)` placed 203 nits at `229/255`, 400 nits at `250/255`, and 500 nits at `253/255`, crushing the entire 400–1000 nit highlight range into 5 sRGB steps and lifting midtones (e.g. 51 nits -> `137/255`, +18% brighter on a 240-nit HDR monitor). The exact same curve was shared by forced-SDR video (`video_color_conversion_shader.h`), whose `[HDR->SDR]` log line also still printed stale `headroom=80%` / `sdrWhiteNits` values.
- **Fix:** Replaced `ToneMapBt2390Nits` with Extended Reinhard (`x * (1 + x / w^2) / (1 + x)`) on `max(R, G, B)` in both `captureengine/media/screenshot_encoding.cpp` and `mediaengine/video/video_color_conversion_shader.h` (keeping 1:1 shadow slope, ~109/255 18% grey, ~191/255 diffuse white, ~220/255 at 400 nits, ~229/255 at 500 nits, and 255/255 at 1000 nits while preserving saturated highlight chroma). Unified the policy/constants and exact 10-bit PQ (`DecodeSt2084Code10`) + bit-exact sRGB8 (`QuantizeLinearToSrgb8`) LUTs into `common/graphics/hdr_tonemap_policy.h` (zero per-pixel `std::pow` on 10-bit HDR10 CPU screenshots; validated live in `20261221_172619` at `100.6 ms` vs `543 ms`, side-by-side better balanced than Windows Photos' HDR→SDR), added full-frame integer histogram peak analysis (`AnalyzeHdrFramePeak`: 1:1 SDR passthrough for pure-SDR scRGB desktops and upward-only `p99.9` extension above 1000 nits while ignoring 1-pixel outliers like the 10,000-nit pixel in `172619`), wired `[Video] hdr_nominal_peak_nits` into `CopyCB::hdrPeakNits` for forced-SDR video, updated `[Screenshot]`/`[HDR->SDR]` logs, and added highlight-headroom, peak-selection, and CPU-vs-HLSL parity tests (`tests/test_hdr_tonemap_parity.cpp`, ±1 LSB across HDR10 PQ, scRGB, and 4000-nit peak) (`screenshots.md`).

### 2026-12-21 - Session `20261221_152250` (Talos DX12 `0.1.7787`): verified in-place rebind; fixed XeFG half-rate capture and DLSS FG startup lead-clamp skips

- **Verified `0.1.7787`:** 3/3 in-place capture rebinds (DLSS→XeFG, FSR proxy→real, FSR→Streamline; 0 texture reallocations, 2.4–2.8 ms max capture cost), 4/4 `ResizeBuffers`/`ResizeBuffers1` clean (`before=[0,0,...]`), 0 uncovered overlay frames across all 3 swapchain handoffs, clean `0->4` DLSS FG factor, exact `113875000 us` A/V sync (`maxAudioDelta=0 us`).
- **XeFG 2x recorded at ~56 fps instead of ~108 fps (`15:29:32`–`15:29:44`):** `libxess_fg.dll` submits its generated+real pair ~1.3–1.6 ms apart on the CPU while the GPU/flip queue paces them ~9.1 ms apart (`gpuQueue` 2.3 ms vs 10.4 ms). Because XeFG routed through the raw-CPU `ShouldSkipCaptureForTargetCadence()` (`minSpacing=1823 us` at 120 fps CFR), Output 2 of nearly every pair was dropped (`610/1096` captured). Routed runtime-owned XeFG generating outputs through `DX12_PlanRuntimeOwnedOutputCapture` (`FinalOutputTimelineState` refined by `xefgSwapChainSetPresentId`, display-timing watermarks, spread-timestamp cadence gating, and pre-third-party adoption).
- **DLSS FG 4x startup `leadClamps=37..47` and `DupSrc=36..68` (`15:29:00`, `15:30:12`):** 1x warmup + a 260 ms NGX CreateFeature pause left the 1 s `metrics->GetCurrentFPS()` lagging at ~70–95 fps for ~500 ms after 138.4 fps 4x bursts started, pinning virtual lead at `76–88 ms` and compressing clamped burst timestamps below `minSpacingUs=3646 us`. Added burst-head arrival-interval convergence (~50 ms window) to `FinalOutputTimelineState` and `ShouldBypassCadenceSkipForVirtualLeadClamp` (`adc77fcf`).

### 2026-12-21 - Session `20261221_140328` (Talos DX12, VRAM-constrained): in-place capture rebind and stale NGX creation factor

- **FSR FG switch stall (`381.6ms` at `14:07:33`, `403.0ms` at `14:09:31`):** `SharedCaptureD3D12::IsInitializedFor` and generic swapchain-change cleanup forced tearing down and reallocating all 16 `3840x2160` `R10G10B10A2` shared textures 8 times in 4 minutes on the same device/size/format (~530 MB each, amplified by ~11.5/11.9 GB VRAM pressure). Added `SharedCaptureD3D12::TryRebind` (defers non-blockingly while a held copy or prior copy fence is in flight, resets per-swapchain queues and unpaired GPU timer state, preserves textures/handles/fence/transport generation) and kept the live generation across generic swapchain changes while recording (`de308144`). Follow-up review fixes: `PublishDX12CapturedFrame` now calls `TryRebind` unconditionally and `CaptureFrame`/`RefreshEmbeddedCopies`/enable-epoch tracking close `m_RebindDeferral` when the bound chain resumes or capture stops (`adc9660e`), and `TryRebind` recreates `m_CommandList` and all 16 `m_CommandAllocators` before binding the new chain so no old-chain command object can retain back-buffer references after `ReleaseForSwapChainResize` stops targeting it.
- **DLSS 2x→4x→2x blip (`14:08:14.793`–`14:08:15.346`):** Streamline reused an `NVSDK_NGX_Parameter` block carrying `DLSSG.MultiFrameCount=3` (4x) from an earlier activation when creating the new DLSS FG feature after a fresh `2x` `SetOptions` request; `58e23738` only blocked `kCreation` once an evaluation had been seen. Reordered `DLSSFactorSource` so `kCreation` only seeds when `previousEffective < 2` (late injection / unhooked Streamline), with `ChangeGate` logging when a conflicting creation factor is ignored (`overlay-fg-status.md`).

### 2026-12-21 - Review of the 2026-12-20 commits: DLSS FG factor flips, FSR self-heal over DLSS FG

- The measured DLSS FG factor (`76e27f96`) overwrote the runtime's evaluated one and flipped during every FG switch (`20261220_154614`: 4x, 512 changes in 7 s; `20261220_214808`: 6x). `FGCompatibility` now decides alone and a measurement has to be proven (`overlay-fg-status.md`). 19 of 22 new transition tests fail on the old code.
- The FSR self-heal (`187da839`) no longer applies while DLSS FG is on.
- Removed the HLSL `CompressRec709Gamut`, unused since `b75e6fb4`.
- Pending on hardware: a static 4x or 6x switched on and off (one `DLSS FG multiplier` line per switch), FSR <-> DLSS in Talos and GTA, and Horizon with OptiScaler still correcting 2x to 3x (`source=measured`).

### 2026-12-20 - HFW + OptiScaler (`dargo7`/`dargo8`): 180->60 judder, dark/pale HDR->SDR PNG, and PCL/NvAPI latency

- `dargo7` (0.1.7744) and `dargo8` (0.1.7774, built 16:18:35, predating `17ea5940`), HFW DX12 on RX 9070 XT 240 Hz with OptiScaler (`WINHTTP.dll`) + FakeNVAPI (`nvapi64.dll`):
  - **Video stutter (`dargo7`):** game ran at exact 180.00 fps (2x FG from 90 fps base), but the pre-`17ea5940` greedy cadence gate (`minSpacing=7292 us` > `5556 us`) dropped every second frame (`SrcFps=90.00`, `SelDrop=30`), causing 100% 3:2 judder (11.1/22.2 ms steps) at 60 fps CFR. Replaying `dargo7` timestamps through `EvaluateCaptureCadenceStep` (`17ea5940`) yields 0% bad steps; added `PhaseAdvancingGateEliminates180To60FpsThreeTwoJudder`.
  - **Dark/pale HDR->SDR `.png` (`dargo8`):** same raw 4K `R10G10B10A2` `BT2020_PQ` frame produced a good `.avif` and a dark/washed-out `.png` because `ConvertHdrPixelToSdrBgra` scaled linear luminance by 0.8, divided native HDR10 by Windows' 240-nit SDR slider instead of BT.2408 203 nits, and desaturated clipped highlights. Replaced both CPU screenshot and HLSL forced-SDR video tone maps with BT.2390 maxRGB EETF + 203-nit PQ reference (`screenshots.md`).
  - **PC Latency still `Latency est.` (`dargo8`):** `dargo6`'s 3x FG multiplier fix verified (`multiplier=3 baseFps=75.3 outputFps=227.2`), but `sl.pcl.dll` unloaded 14 ms after load (before `sl.reflex.dll` took the same base address), so `TryResolvePCLFeatureHook` never queried `slGetFeatureFunction(kFeaturePCL, "slPCLSetMarker", ...)`, and `NvAPI_D3D_GetLatency` only tried the unwrapped swapchain device with zero diagnostics. Relaxed PCL query eligibility (`IsPclFeatureQueryEligible`), added Streamline-accepted D3D12 fallback device + `ChangeGate` probe logging in `system_latency_native_d3d.cpp`, and logged unhandled/failed app PCL/Reflex marker lookups (`overlay-rendering.md`, `overlay-fg-status.md`). Live RX 9070 XT + OptiScaler retest pending.

### 2026-12-20 - Hardcore FG switch validation (`20261220_201446`), stale FFX context linkage fix, and display-timing engine tests

- `20261220_201446` (0.1.7777, Talos DX12, 4m25s @ 120 fps AV1 hybrid MP4 across DLSS 2x–6x ↔ FSR ↔ XeFG): validated timestamp-ordering fix (0 freezes, 0 media warnings, exact `265000000 us` A/V duration, `orderShiftUs=0/10280` caught cleanly at `20:17:32.166`, `uncovered=0` across all 5 swapchain handoffs).
- Found and fixed stale FSR FG status drop at `20:19:55`: `FrameGenerationRoutingState` in an anonymous namespace in `hook/ffx/ffx_hook_internal.h` gave `ffx_hook_g_FrameGenerationRoutingByContext` per-TU internal linkage, so destroying a retired effect context always saw an empty map and cleared global FSR FG status (`overlay-fg-status.md`). Added `FlowFSR.DestroyingStaleEffectContextPreservesActiveFSRFGStatus`.
- Extracted `FinalOutputDisplayTimingEngine` (`common/capture/capture_policy/final_output_display_timing_engine.h`) from `MediaEncoderSession`, added multi-second stateful replay unit tests and FG flow bridge `FlowDLSSDynamicFactor.SixToTwoSwitchWithCfrGateFeedsMediaDisplayTimingEngineCleanly` (`cfr-capture-sync.md`).

### 2026-12-20 - Inject video freeze on 6x→2x DLSS FG switch (`20261220_194939`)

- `20261220_194939` (0.1.7776, Talos DX12, 120 fps AV1 hybrid MP4): first 77 s under 6x MFG were smooth (0 dup/s, 0 lead clamps), then switching 6x→2x froze the video on `frame=9976` for the rest of the recording (`frame=9975` held +8.5 s, `frame=9977` +9,096 s, `timestampCorrectionUs` wrapping `int64_t` every ~8 s).
- Pre-existing bug in `RefreshInjectFinalOutputDisplayTiming`: `PreserveFinalOutputTimestampOrder` overwrote `queuedFrame.timestamp` in place and fed it back in on every tick for resolved frames, compounding shifts exponentially whenever a fallback/claimed frame trailed a resolved frame, and shared one shift across resolved and virtual domains. Fixed via immutable `QueuedFrame::resolvedTimestamp`, separate resolved/virtual shifts, saturating math, and `orderShiftUs`/`resolvedTimestamp` logs (`cfr-capture-sync.md`). HW retest pending.

### 2026-12-20 - 6x DLSS MFG inject recording stutter (`white2`): virtual lead, cadence gate, copy-pipeline reserve

- `white2` (0.1.7774, DX12, 6x MFG 23.1→138.4 fps, 60 fps CFR, 16.4 ms audio delay): game display pacing was smooth (`displayJagUs ~0.2 ms`, 0 slow Presents), but recording had 90 `DupSrc` repeats (up to 12/s) with `bufferedI=3`, `HoldWithCandidate=0`, `leadClamps=1480` (100% of bursts), `Input=69.3 fps`, and GPU copy completion `by=19.8/27.3/29.8 ms`.
- Fixed all three causes (`cfr-capture-sync.md`): raised `maximumVirtualLead` to `kMaxDLSSFGMultiplier` (6) + `intervalUs`/`maxVirtualLeadUs` logs; replaced greedy capture cadence gate with phase-advancing `EvaluateCaptureCadenceStep` + `accepted=` log; added texture-pool-bounded startup `ComputeInjectCopyPipelineDelay` reserve + pending-tail starvation and copy-lag diagnostics (`[AVSyncApply] inject_copy_pipeline_delay`, `PendingTailStarved`, `CopyWallMax`/`CopyTsLagMax`). Unit + replay tests pass; hardware retest pending.

### 2026-12-20 - HFW + OptiScaler `120/2x` instead of `80/3x`, and silent `pclSetMarkerHooked=0` (`dargo6`)

- `dargo6` (build 0.1.7744, HFW SL 2.2.1 + OptiScaler `WINHTTP.dll` co-resident SL 2.14.16, RX 9070 XT, 240 Hz): `SetOptions` asked for 2x (`generated=1`) while producing 3x (`512` `SetOptions` / `6.400s` = 80.0 Hz, `sessionEpoch` +`1536` = 240.0 Hz). `appStream=stale` and `pclSetMarkerHooked=0` forced `240/2=120`. Fixed via `ApplicationTagCadence` + `ResolveMeasuredFGMultiplier` (`overlay-fg-status.md`).
- PC latency stayed estimated because (1) `TryResolvePCLFeatureHook` failed silently against HFW's SL 2.2.1 interposer despite co-resident `sl.pcl.dll`, (2) `slReflexSleep` ran on `T3898` while `T3EC0`/`T3B80` presented (`sleepOtherThread=6548`), and (3) `NvAPI_D3D_GetLatency` yields no Streamline markers on AMD. Added rate-limited query diagnostics + pinned co-resident `sl.interposer.dll` fallback under `proactiveScan`. Live retest pending.

### 2026-12-20 - Two long recordings clean; a miscounted seam, peak10s, load notes

- Sessions 20261220_124435 (34 min, `dxgi_dup`) and 20261220_134054 (44 min, WGC) to the same network drive: no warning, all
  tracks end on the same sample, repeats in play 0.76% and 0.55%, none of them ours. The shorter fragments are validated:
  longest write 608 and 735 ms (was 2052), queue at most 18 MB (was 49).
- A hard seam that cut nothing: `multi-audio-capture.md`, drift lane. `peak10s`: `nvenc-encoding.md`. Notes for options that
  load the GPU, maximum bitrate as a basic setting: `webui-settings-fields.md`.

### 2026-12-20 - First long hybrid MP4 to a network drive: two false alarms, smaller fragments

- Session 20261220_100517 (29 min WGC, Fortnite, 27 GB): file exact, 0.1-0.2 repeats/s in play, game track in step from the
  first second (+0.06 ms), seven single stalls without a false overload. That validates the fixes of 2026-12-19.
- False `Post-mux audio duration mismatch` on every MP4: padding taken off twice. `cfr-capture-sync.md`, post-mux probe.
- 105 `Mux write blocked` warnings: 1 s fragments. Now 0.25 s, and why not `frag_size`: `recording-output-paths.md`. Pauses
  are information now, the queue warns (`regression-testing-and-logging.md`).
