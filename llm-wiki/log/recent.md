# llm-wiki Log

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

### 2026-12-19 - The Windows 10 WGC freeze is a deadlock, not the session close

- The reporter's right session (0.1.7168, 19045): callback and encoder stand still 160 s into an MKV recording, minutes before
  the stop. WGC's callback owns the D3D11 device's lock there and CE's lock order was the opposite. Evidence, fix and what is
  measured by whom: `wgc-capture.md`, "The capture callback can own the device's lock". Windows 10 run pending.
- The close-in-background change of the same day addressed a guess. Lesson: a stop that hangs is judged from the last sign of
  life of every thread, not from the stop's own last line.
- New: a live CFR recording without an encoded frame for 10 s is logged and dumped (`[RecordingProgress]`).

### 2026-12-19 - MP4/MOV recordings are hybrid: fragments while recording, a regular file at stop

- `[Output] mp4_mode=hybrid|regular|fragmented` replaces `fragmented_mp4` (read, ignored). Facts, proof and log lines:
  `recording-output-paths.md`, "MP4/MOV file types". User test pending: network drive, long WGC recording, forced end.
- Found on the way: FFmpeg refuses a file that ends inside a `moof`, so some interrupted fragmented recordings were kept as
  `capture_incomplete_*` although all earlier fragments were intact.
- `VideoConfig` is compared as a whole now; the hand-kept field list had missed the MP4 switch.

### 2026-12-19 - Stopping a WGC recording no longer waits for Windows to close the capture

- Began as a guess at the Windows 10 report above, which turned out to be a deadlock. Design, log lines and what is unproven:
  `wgc-capture.md`, "Nothing waits for Windows to close a capture".
- MP4 is not the cause by itself: the WGC stop waits for nothing a stalled writer holds. The repaired file says
  `fragmented_mp4=true` or a file that was already complete, because a plain MP4 without its index cannot be repaired.
- Asking for logs: name the folder from before the restart, with a `media_*.log` inside. The newest one is always the wrong one
  after a hang.

### 2026-12-19 - A game's track starts in place, and a driver stall is no overload

- Both follow from `20261219_192207` and are fixed, hardware run pending. `multi-audio-capture.md`, "The first recorded packet":
  the answer about the stream's delay came milliseconds after the start, so 3 of 6 recordings began 3-7 ms early.
  `cfr-capture-sync.md`, "A stall is no overload".
- Log wording: corrections in silence are `silentCorrections`, no longer gaps or bridges. Check next time: `delay found ...;
  corrected before any of it was recorded` in every recording with at least 0.75 s of game sound before the start.

### 2026-12-19 - WGC against desktop duplication on 0.1.7762: equally smooth

- Session `20261219_192207` (Fortnite, 19:37 min WGC, then 23:08 min desktop duplication): keeping both pictures of a pair works,
  0.38 repeats a second (3.46 before) against 0.49. Numbers: `cfr-capture-sync.md`, "Source frames that repeat a timestamp".
- Tracks exactly as long as the video, bitrate +0.1%. The 5.9 ms "gap" in the game's track was a correction made in
  silence, not a loss. Other repeats are alt-tabs, loading and the game's own 30 and 60 fps screens.
- Rare: the encoder thread was held for 35-75 ms without using CPU, once in play (20:14:31, 2 repeats) and at loading.

### 2026-12-19 - Frames with a repeated timestamp are pictures of their own

- Session `20261219_184509` (0.1.7761, Fortnite, WGC, 15:25 min): 948 of 953 compared second frames showed a new picture and
  none was shown again, so dropping them loses pictures. Numbers and what a fix has to do: `cfr-capture-sync.md`, "Source
  frames that repeat a timestamp".
- Fixed the same day: CFR recordings keep both and the smoother places them. Desktop duplication has no such pairs and was the
  smoother one in the old logs (0.0-1.4 against 2.5-3.5 repeats a second). Hardware run pending.
- `SameStampFramesTest` was flaky (it read back without waiting); the tests now wait, capture still never does.
- Rest of the run clean: no lost audio, all tracks as long as the video, bitrate -0.6% of the target. 1,350 black frames are
  the recording start and an 11 s alt-tab (`[PrivacyBlackout]`), as intended.

### 2026-12-19 - 35 min WGC run on 0.1.7760: audio clean, one open question about the picture

- Session `20261219_174638` (Fortnite): no lost packet in the game's track, also while loading at 85% CPU; `gapEvents=0`,
  `bridged=0/0`; no start warnings. The recording start itself was only at 43% CPU, so the 98% case and the cover have not run.
  Tracks within 0.45 ms at all sampled points; the program stream was renewed at 22:33 (30.14 -> 1.26 ms) without a cut.
- Open: whether the second frame of a pair with one timestamp shows a new picture. Now measured and logged, see
  `cfr-capture-sync.md`, "Source frames that repeat a timestamp". The expected R10 pool refusal is no longer a warning.

### 2026-12-19 - First VBR and drift run: both fine, but the game's track had holes

- Session `20261219_073241` (0.1.7759, Fortnite twice, 15 and 17 min): bitrate +0.1% and +1.1% of the target with one-second
  peaks of 210 and 216 at a maximum of 200 Mbps; the two tracks within 0.2 ms after 3 and 10 min, so the drift fix works;
  video complete, repeats only where the game delivered no frames (start, alt-tab, loading). The network target stalled for up
  to 2.4 s without loss.
- Found: short holes in the game's track, lost and not paused. Fixed by priority, precise polling and a cover for what still
  gets lost; the log now names who lost it. The overrun warning at the start was about sound from before the recording.
  Details: `multi-audio-capture.md`, "Lost packets".

### 2026-12-19 - User report: VBR 10% above its limit, scaling settings shown at the native size

- Scaling rows are hidden while they do nothing (`webui-settings-fields.md`); 0 is accepted and explained as maximum bitrate.
- Overshoot: rate control unchanged until the cause is known. The log now states achieved against target bitrate; candidate
  causes in `nvenc-encoding.md`, "Achieved bitrate and overshoot". Waiting for the user's log.

### 2026-12-18 - Review of the day's commits: what was real, what was not

- Another agent reviewed `1872e1e3..ed15e10b` by reading. Real and fixed: a program on an output that delivers a packet after
  the others was never matched; the default output and its name were measured at the same time; a log writer could be
  destroyed under a crashing thread; failed measurements were never repeated; reference captures ran on after some stops;
  learned clock drift survived a device change; a stream dropped a game on an unrecorded output; several Web UI races.
- Not changed: the epoch offset of a renewed stream (reporting the number the stream had before is its purpose), one log
  line in 2^32 that goes to the file directly, lines above 4 KB from a game's thread, a notice replacing another notice.
- New: outputs that change during a recording are followed. Microphone delays stay as they are, reasons in
  `multi-audio-capture.md`.

### 2026-12-18 - First recordings with the new audio engine: clean logs, three older sync faults in the files

- Session `20261218_140856` (0.1.7751, four inject recordings of Heroes of the Storm, one DXGI duplication of Fortnite, 1 to 18
  min): no losses, every track exactly as long as the video, and the user found nothing. Comparing the two audio tracks in the
  files still showed the game's track drifting by 27 ppm, which recordings of older builds have too. Lesson: counters and time
  stamps cannot prove sync; compare tracks in the file (both contain the game's sound).
- Fixed in 6b635225 to 7d1616b0: the program's stream is timed against its output (`multi-audio-capture.md`), pictures after a
  stall are chosen for their slot and reservoirs thin evenly (`cfr-capture-sync.md`), logs are written in the background
  (`regression-testing-and-logging.md`), a program takes its own output's delay.
- Older issues met on the way, also fixed: the drift lane left every device a steady offset (0.28 ms at 28 ppm) and the
  resampler's 16 held samples another 0.33 ms; a game's render thread wrote long and important log lines to the file itself
  (4c3849b0); 230 s of the unit suite were idle waits of the telemetry fixture.
- Next hardware run: one recording of 15 minutes or more with a game track. `[ProgramAudio]` names the delay; two tracks must
  stay within about 1 ms of each other.

### 2026-12-18 - Several sound devices at once: engine, page and warnings

- Audit and full implementation, f1088b86 to 6e569fb3. The engine now runs in tests against simulated sound cards that emit a
  time code; that exposed what reading had missed, a pull-side "drift" lane that sped sound up whenever the picture trailed.
- One recorder per endpoint and track, delay per output, device picker by the recorder's rules, track titles, live warnings
  (API 2.4) and the connected-devices card. Current state and rejected ideas: `multi-audio-capture.md`, "Current model".
- No hardware run with several devices yet, and the microphone test never met a real microphone.

### 2026-12-17 - Web UI: nobody has to guess how to spell a setting

- User report: is `125` or `125Mbps`, `16` or `16-bit` right? Some guesses were silently misread (125 bits per second,
  24-bit). Numbers now carry their unit, words are picked, Custom opens a field, and a wrong edit keeps Apply off.
- Rules, sources, traps and tests: `webui-settings-fields.md`. Verified in the headless browser suite only.

### 2026-12-16 - Spiky display graph with MFG on a Radeon is real flip bunching, not a CE timing fault

- `dargo4`/`dargo5` (RX 9070 XT, 240 Hz, OptiScaler + DLSS Enabler): flat with V-Sync on, spiky with it off at the same frame
  rate, while presents stay even. No AMD FSR swapchain is involved. No code changed. Numbers, mechanism and the open CE-closed
  check: `dxgi-late-overlay-injection.md` (Round 3).

### 2026-12-16 - Alan Wake 2 + OptiScaler crash blamed on the FPS limiter is the focus-return crash from `dargo4`

- Session `dargo5` (0.1.7168): same `sl.dlss_g+0x3f429` null read as `dargo4`, where the limiter was off throughout. It follows the
  DLSS-G OFF/ON pair on alt-tab return in 2x/4x MFG (Enabler re-creating its FFX context); 3x returns survived. No CE code changed.
  Evidence, the CE-side checks and the open CE-closed test: `dxgi-late-overlay-injection.md` (Round 3). CE PDBs for 0.1.7168 were
  not matched; no CE frame is in the faulting stack.
- Follow-up the same day: the gaps this analysis hit are closed (fault time and call chain saved when the fault is raised, last
  Streamline tag calls in the FG trace, process id in pre-termination dump names). See `debug-tools.md`. Not yet seen in a game.

### 2026-12-15 - Stable release 0.1.7168 (55 min 12 s, six assets attested)

- Run `49608610637` on `b071a033`, dispatched with `python tools/stable_release.py dispatch --yes` once the
  preflight below was green. Every step passed on the first attempt: sync, toolchain junctions, FFmpeg retire,
  resolve version (0.1.7168), preflight, the clean verify gate (unit suite green, 310/310 flow scenarios with the
  full-frame post-process pass in 403 s), attest, publish, summary. Six assets; `gh attestation verify` accepts
  `captureengine-setup-0.1.7168.exe`.
- The preflight needed two rounds before it dispatched: the size-ratchet splits below, then the cold-lint findings
  in units the clang-tidy cache had never covered (see `stable-release.md`, invariants). Both rounds re-ran the
  full local gate, so the state that shipped was tested, not assumed.
- Changelog promoted to `## v0.1.7168` and committed via a PR, as the procedure prescribes.

### 2026-12-15 - Three units split at the size ceiling (stable-release preflight)

- `python tools/stable_release.py dispatch` failed its preflight on `size_ratchets` (and the same check repeated as
  `clang_tidy_ratchet`) for three files that grew past 800 lines without an accepted baseline entry:
  `llm-wiki/dx12-overlay-third-party-coexistence.md` (825), `testapp/vulkan_fg_switch_wsi.cpp` (806) and
  `tests/test_streamline_runtime_policy_part2.cpp` (804). Contents moved unchanged: part2 -> `tests/test_streamline_runtime_policy_part3.cpp`
  (the slDLSSGState struct-version group; 727 + 84 lines), the swapchain unit -> `testapp/vulkan_fg_switch_wsi_present.cpp`
  (the FidelityFX present path with its provider fault filter; 703 + 104), and the coexistence page ->
  `llm-wiki/steam-overlay-bypass.md` (the non-SL Steam bypass record; 473 + 366).
- Follow-ups the split required: `VulkanFgBuildPolicyTest.AsyncPresentUsesValidQueueAndPerImageSemaphoreOwnership` read
  the present path from the swapchain unit and now reads both files, and the new test app unit is registered in
  `tools/build/build_testapps.py` between the swapchain and the renderer unit.
- **Intermittent, not a regression:**
  `FlowDLSSUnloadOrder.GTAOrderLetsStreamlineDispatchTheDestroyBeforeTheReplacementChain` failed once in an unfiltered
  gate (8 scenarios at a time) with three D3D12 debug-layer ERRORs: id=907 x2 (`ExecuteCommandLists ... may only be
  executed on the command queue associated with that buffer`; buffer queue `FlowGame_GameQueue`, attempted
  `FakeDLSSG_PresentQueue`, `ceSubmission=post-process insideECL=1`) and id=232 x1. The same scenario passed 6/6
  standalone runs and in the next full gate (310/310). Reproduce by hand with a clean log directory: the runner
  rmtree's `build/flow_tests/logs/<Suite.Test>` first, and a stale `hook_debug.log` fails the `[SL UNLOAD ORDER]
  forwarded` count assertion for the wrong reason.

### 2026-12-15 - DLSS MFG 5x shown as 4x and 6x as 2x

- Session `20261215_164927` (build 0.1.7734, W3, `nvngx_dlssg` 310.9.16): the game requested 3, 4 and 5 generated frames
  (`slDLSSGSetOptions generated=4->4`, `5->5`, `capabilityMax=5`) and the driver presented matching batches
  (`SetFlipConfig numFramesPerBatch=5`, `6`), while CE published 4x and 2x.
- Root cause: every place that read the live factor had its own upper limit of 4x (3 generated frames). Streamline's
  request fell back to the 2x default, and the NGX evaluation's count was dropped as "no evidence". 5x then read 4x because
  NGX's parameter object still held the previous activation's count (3) at `CreateFeature`; at 6x it held 4, also out of
  range, so the default 2x stayed. **The count read at creation can be the previous activation's; the first evaluation
  corrects it.**
- Fix: `kMaxDLSSFGMultiplier` (6) and `NormalizeDLSSFGFactor` in `dlss_frame_generation_policy.h` bound every factor: NGX,
  Streamline, `FGCompatibility`, the limiter's groups/cadence/driver target, the final-output clock and the Vulkan layer. An
  unsupported count now logs `NVNGX FG: ignoring DLSSG.MultiFrameCount=`.
- **`dlss_fg_factor` takes 5x and 6x too** (user: no difference to 2x-4x). Only Streamline's options were limited to what
  the runtime supports; NGX evaluations got the configured count regardless, so a forced 6x on a 4x runtime would have told
  each evaluation the wrong group length. `hook/ngx/dlssg_capability.h` holds the runtime's own limit
  (`DLSSG.MultiFrameCountMax`, `numFramesToGenerateMax`) and the NGX and Remix routes stop there
  (`FlowNGX.AForcedFactorStopsAtTheRuntimesLimit`; log `configured Nx is above what this GPU and runtime support`).
- Coverage: `FlowNGX.FiveAndSixTimesFactorsArePublishedThroughTheMenuSwitch` (before: 5x published as 4x) plus the policy
  tests; the fake `sl.dlss_g` reports `numFramesToGenerateMax=5` like the shipped one. No hardware run yet.

### 2026-12-15 - Overlay gone for 1.2 s and 0.5 s while Talos started with DLSS FG

- Session `20261215_154927` (build 0.1.7733, Talos PID 400, Steam overlay + OptiScaler as `WINMM.dll`, DLSS-G 4x): after
  PostSL had drawn outputs 31-37, present 38 (after a 439 ms gap) carried no overlay and stayed on screen for 1207 ms;
  39 was drawn on DLSS-G's worker thread; then 63 presents on the title's thread had none until 500 ms after the second
  gap. Evidence: `overlay_us=0` in `perf_metrics` rows 32-94, `PostSL warmup stall service could not run`, next PostSL
  submit (#9) 511 ms after #8. The launch before it (PID 8692) had no gap while PostSL settled and lost nothing.
- Root cause: `ShouldTreatStreamlinePresentAsSyntheticReentrant` exempts a Streamline present on the monitored thread for
  500 ms after a Present gap above 250 ms inside the startup window, as a top-level bootstrap candidate. The candidate
  route refuses a confirmed PostSL, the standalone route waits for the end of settling (9 confirmed frames), and the normal
  route skips its draw because PostSL is confirmed: no route drew. The exemption now ends with PostSL's confirmation.
- **The coverage ledger hid it** (`uncovered=0`): every undrawn Streamline present inherited coverage. With PostSL
  confirmed and no official UI tag coverage there is no drawn frame to inherit from, so such a present now counts as
  uncovered (`gate=postsl-owned-output-undrawn`, `ShouldInheritFGComposedCoverage`).
- Coverage: `FlowDLSS.LoadingGapsWhilePostSLSettlesKeepTheOverlayOnEveryOutput` (before: 111 of 402 outputs drawn),
  `DXGISharedTest.EveryConfirmedPostSLStreamlinePresentHasADrawingRouteAfterALargeGap`, `OverlayCoverageInheritanceTest`.
  All 308 flow scenarios pass with the stricter ledger. Hardware: Talos session `20261215_163530` (0.1.7734) drew every
  present (2701 rows, no uncovered line), but its 455/887 ms gaps came after PostSL had settled, so the fixed case itself
  (a gap above 250 ms within PostSL's first 8 confirmed frames) has not recurred on hardware yet.
