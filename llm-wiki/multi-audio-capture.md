# Multi Audio Capture

Last cross-checked: 2026-12-26 (start, stop and thread rules of "Current model"); 2026-12-19 ("Current model" below; of the older sections only statements about deleted code were
checked and removed)
Stale-risk: medium below "Current model". Commit f1088b86 deleted the pull-side drift, drain and trim lanes, the startup
rebase and the `[AppLatency]`/`[AppDrain]` logs; a remaining mention in an evidence section is history. The analyzers in
`tools/analysis/` still read those lines from old logs.

## Current model (2026-12-18)

- A sample's place on the timeline is fixed when it enters the ring (30 s in every mode). Nothing on the pull side changes
  speed or drops samples; ring level only says how far the picture trails. Clock drift is corrected only at ingest
  (`audio_sync/placement_drift_policy.h`).
- `audio/audio_backend.h` is the seam to the machine (devices, per-program capture, clock). `tests/audio_device_simulation.h`
  replaces it with devices that emit a time code, so tests state where each recorded sample must be.
- `audio/audio_route_plan.h`: one capture feeds a track once. At run time the current recorder of an endpoint on a track
  keeps it (`AudioPacket::endpointKey`), another source takes over when it stops.
- `common/config/audio_device_selector.h` says what `device=` means ("" default, `communications`, id or name, renumbered
  USB names); `audio/endpoint_lookup` applies it. `js/audio_devices.js` mirrors it; both run
  `tests/audio_device_selector_cases.inc`.
- Render delay is measured per output (`captureengine/media/render_latency_plan.h`). A program gets the delay of the output
  it plays on: `captureengine/media/program_output.h` asks the volume mixer at every start and writes the endpoint into the
  source's `device`. Names are resolved to endpoints before measuring: two markers on one device at once spoil both.
- Outputs may change during a recording, see "Outputs that change during a recording".
- Holes in captured sound: see "Lost packets".
- Every source's clock drift is bent by the intake resampler, program sources included since 2026-12-18. A program's
  packets get their true time first, see "A program's own stream falls behind".
- **The packet a recording starts in is kept (2026-12-26).** Only a packet that ends before the start is dropped
  (`EndsBeforeRecordingStart`, `audio_sync/source_silence_policy.h`); the head trim cuts one that crosses it. Until then a
  first packet that began more than 5 ms early went as a whole, up to 15 ms of a 20 ms packet.
- **A stop waits for every packet (2026-12-26).** The worker acknowledges the drain only after a scan that began after the
  request and found nothing (`AudioLoopState::stopDrain`); every record it takes counts as progress, also a dropped one.
  A device change that is still open then is completed by the worker, because nobody pulls any more
  (`CompleteEpochResetForStop`). What is lost after all is counted in the log.
- **Ingest and pull are two threads.** The ring counts its own startup silence under its mutex
  (`AudioRingBuffer::GetContent`, `Read`); flags and offsets one side writes and the other reads are
  `ce::CrossThreadValue` (`common/platform/cross_thread_value.h`). Waits for the audio worker go through
  `MediaEngine::audioDrainSignal` (`ce::WakeSignal`, `common/platform/wake_signal.h`), whose waker takes the waiter's lock;
  the older ones notified without it and could be missed for good.
- **After a device change the resampler's tail** may only fill what the track has not encoded yet
  (`FlushCaptureResamplerForEpoch`). For one channel the bound overflowed to -1 and a mono microphone stayed silent.
- **Audio-only recordings** end every track at the longest one's time, through the encoders' own end trim
  (`MediaEngine::FinishAudioOnlyTracks`), whatever their sample rates. A start in which no capture came up fails and removes
  its file (`AbandonAudioOnlyStart`); one that lost only some sources is reported as degraded.
- `audio/live_audio_health.h`: device gone 2 s, or a microphone without one sound for 20 s ->
  `CaptureState::recordingAudioWarnings` -> overlay notice, `ce_status_info_t.recording_audio_warnings` (API 2.4), Home.
- `audio/track_titles.h` names tracks; the bracketed part of a device name is left out because it can be a person's name.
  MP4/MOV titles are only read back by FFmpeg as `handler_name` (`mux/track_title.h`).
- Web UI: `api/v1/audio/levels` uses Windows' meters and opens no stream; `api/v1/audio/listen` opens one microphone for 15 s.
- A live stream has one track. A program next to a recorded output carries `AudioConfig::onlyWhereOutputIsNot` and gives way
  on that track while the output it plays on is recorded there (`IsHeardThroughAnotherSource`).
- Rejected: recording all devices by default (Bluetooth call mode, privacy, players play only track 1).
- Rejected (2026-12-18): finding out a microphone's delay by itself. A microphone's stamps say when Windows recorded it,
  which is right for the picture; a wired one is expected to be a few milliseconds off, a Bluetooth headset far more and
  needs `mic_capture_latency_ms`. Matching the speakers' sound in the microphone to the output would give the way through
  speakers, room and microphone, but correcting by it moves the voice 50 ms or more away from the picture and the face
  camera. A measurement that needs the user's hands was declined by the user. In five recordings with headphones the
  microphone held nothing of the output (correlation against the game track, up to 13 minutes each).
- Open: no hardware run with several devices; the microphone test was never run against a real microphone.

## Lost packets (2026-12-19, hardware run pending)

- **Evidence:** session `20261219_073241` (0.1.7759, Fortnite, DXGI duplication). The game's track had 15 holes (313 ms), most
  of them in the first 12 s at 98% CPU while the game started, up to 100 ms each, and single 10 ms holes later; the second
  recording had one. In the files the game's track is silent there while the output's track has the game's sound, with the
  same offset before and after, so it was lost and not paused. Older logs: 109 holes in `20261217_070124` r0004, mostly none.
  Process loopback flags nothing (no discontinuity); only its time stamps show the hole.
- **Who lost it is not known.** Process loopback reports a buffer of 480 frames although 200 ms are asked for, and the
  reader polled with a 10 ms timeout at normal priority. `audio/capture_continuity.h` now tells: a reader can only have
  missed sound itself when it left the stream unread for longer than what is missing.
- **Prevention:** `common/platform/realtime_thread_task.h` (MMCSS) for the capture threads, the program worker's hand-over
  and the engine's audio thread; `audio/poll_timer.h` polls a program every 5 ms, independent of the system tick.
- **Cover:** `audio/gap_concealment.h` fills holes of up to 120 ms of every source where `AudioLoopCommitSource` used to
  write silence: the sound before goes on with its period, the sound after is continued backwards, one fades into the other;
  full level for 10 ms, silent after 60 ms. A longer hole is a pause: the sound ends within 3 ms. Positions and lengths do
  not change. Nothing is covered across an epoch, a late join or where the export already passed.
- `audio/capture_packet_queue.h` holds the latest 3 s until the first read, because nothing is read before the first video
  frame fixes the start; what falls out is no loss and is not reported. Afterwards the reader may be 10 s behind. The limit is
  time, not packets: 256 packets were 2.56 s, and a slow encoder start (2.9 s) was reported as an overrun.
- The first packet of an endpoint stream is always flagged as a discontinuity and no longer counts as one.
- **Log lines:** `[AppAudioCapture] X ms of audio never arrived ... so this reader was late | Windows did not deliver it`,
  `Continuity summary for PID` at the end, `bridged=holes/samples` in `[STOP AUDIO PLACEMENT]`, `[AudioLoop] Audio thread runs
  at real-time`. `gapEvents` still counts every hole.
- **Rejected:** filling a hole from the output's track. It can contain other programs, at another level.
- **Not every `gapEvents` is a loss.** `20261219_192207` (desktop duplication run) counted 281 samples and `bridged=1/281`, but
  `losses=0`: `StampCorrection` made up for the stream's delay of -7.05 ms at once, because the game had just gone silent
  (peak below -110 dBFS there). Nothing was missing and nothing can be heard. A real loss has `losses` above 0.
  Since 0.1.7763 such a step is marked (`AudioPacket::stampStepHns`), done at once instead of by the lane, and counted as
  `silentCorrections=count/samples`, never as gap, overlap or bridge. `Packet timeline adjust` states the reason of each seam.
- **Next:** if the log says Windows did not deliver it, priority does not help and only the cover remains.

## Outputs that change during a recording (2026-12-18, hardware run pending)

- `audio/output_watch.h` owns the outputs a recording listens to and how late each delivers. Windows moves the default, or
  the user moves the game: the source's own capture follows by itself, what changes is the delay.
- `AudioConfig::captureLatencyMeasured` marks a delay that was measured at the start. Only such a source is moved, by the
  difference to the new output's delay (`audio/stamp_correction.h`). A delay from the settings stays whatever the output.
- An output this session has not measured plays the marker of `audio_latency_probe.h` during the recording: five bursts of
  40 ms above 20 kHz within about a second. On a 48 kHz output (22 kHz marker, -36 dB) they end up in a lossless track, above
  hearing; at 96 kHz and more the resampler removes them.
- Whose session it is follows the rules of `process=` (name, path or the end of one, `process_selector.h`) and includes the
  processes the program started, because its capture hears those too (2026-12-22; before, only the exe name was compared, so
  a game added by path was never found on its output and `onlyWhereOutputIsNot` judged it by the default output).
- Two outputs can play the same sound. Each stream of a program is timed against the one that fits it best, so a renewal adds
  the difference between the two outputs' delays (`OutputsApart`).
- A program heard on no output for 1 s is looked up in the volume mixer (`common/platform/program_audio_sessions.h`), then
  less and less often. Its new output is listened to and matched after about 3 s; the correction then slews at 250 ppm, so
  8 ms take half a minute. In a pause of the sound it is done at once.
- The drift lane gets the slew with each packet (`AudioPacket::stampSlew`) and follows it directly. It used to learn it as
  clock drift and overshot by up to 1 ms. What it learned about a clock is dropped when the endpoint changes.
- Every output is compared over the stretch it has delivered itself. Before, the output that was furthest ahead set the
  window and one that came a packet later was skipped, which is the usual case for a game on a second device.
- Tests: `tests/test_output_watch.cpp`, and the moving default, moving game and stream cases in
  `tests/test_audio_device_simulation.cpp`. Where the new output delivers 45 ms later, the first seconds after the change are
  up to 4 ms off and settle by themselves.
- **Log lines:** `[ProgramAudio] An output heard in this recording delivers X ms late`, `... has played for X s on none of the
  outputs heard; looking for its output`, `Output ... is listened to`, `delay= output= corrected=`.

## A program's own stream falls behind (found and fixed 2026-12-18, hardware run pending)

- **Fact about Windows:** process loopback is a virtual device on the system clock. It hands out 480 frames every 10 ms and
  stamps them with that moment, but the frames are what the sound card's clock rendered next. On a card 27 ppm fast the
  content falls 1.6 ms behind per minute. Nothing shows it: samples per QPC 0.00 ppm, arrival rate against the wall clock
  -1 ppm, `gapSamples=0`, `Drift=0.00 ms`. The packet phase at the start adds -7 to +2 ms (ten recordings).
- **Evidence** (track 1 = game, track 2 = system + mic, positions compared by correlation in the files): +0.2 ms at the
  start to 28.8 ms at 18 min (0.1.7751 `20261218_140856` r0003), 25.9 ms (r0004), 22.8 ms (r0005, DXGI duplication);
  56.5 ms at 30 min on 0.1.7168, 42.9 ms at 28 min on 0.1.7744, 48.9 ms at 30 min on 0.1.7749. So it predates the
  2026-12-18 audio work. The delay does not reset when the program's sound pauses (1.36 s of gaps, same line after them),
  and a new capture starts without it.
- **Fix:** `audio/program_delay.h` compares the program's stream with the outputs' loopback streams by phase correlation
  (4 s windows on a 12.5 kHz mono grid, every 2 s, about 1 ms of CPU) and fits a line through five minutes of answers.
  `audio/aligned_program_capture.h` wraps the program captures: it corrects the time stamps by at most 250 ppm (0.4 cent),
  faster only in silence, and renews a stream that is 30 ms behind. The second capture runs beside the first until it is
  measured, then one packet fades from one to the other, accurate to 0.3 ms in tests. The lane then bends the drift.
- **The first recorded packet (2026-12-19, hardware run pending):** 3 of 6 recordings began with the game's track 3-7 ms early
  (+3.15, +6.06, +7.04 ms in the files, the others 0.02). Comparisons are due every 250 ms of sound, and the one that gave the
  answer came 5-14 ms after the recording start; from there on 250 ppm take 28 s for 7 ms. The last packet before the start
  now asks for a comparison (`ProgramDelay::Update(outputs, now)`) when one is due within 150 ms. Programs are also polled
  after all outputs, whatever order the settings have, because at the start there must be something to compare with. Not
  covered: less than 0.75 s of sound before the start, or a game that was silent until then.
- An output a program plays on that is not recorded is listened to for its time alone (`audio/output_watch.h`).
- Real sound gives scores of 0.3 to 0.9, unrelated sound below 0.04; the answer comes after 0.75 s. Windows' stamps for an
  output wander by about 1 ms within a minute, which is why a line is fitted and single answers are not followed.
- **Log lines:** `[ProgramAudio] ...: delay found, its own stream is X ms early|late against output N` and whether that was
  corrected before any of it was recorded (until 0.1.7762: `runs X ms late`), `delay= corrected= score=`
  every 5 ms of change, `starting a fresh stream beside it`, `continues on the fresh stream`, and one line at the stop with
  `answers= unmatched= jumps= renewals=`. Many `unmatched` with no answer: the program plays where nobody listens.
- **Rejected:** correcting by the card's clock rate alone. It needs assumptions about Windows' buffering (a pause, a slow
  card) that nobody here can check, and it misses the phase at the start.
- **Open:** a card that runs slower than the system clock. The stream then runs dry now and then; the simulation assumes an
  empty 10 ms tick, which would be 10 ms of silence every few minutes. No recording from such a card exists yet.

## Closed-epoch track bootstrap deadlock and `ERROR_ACCESS_DENIED` worker churn (2026-12-06)

Session `20261206_123813` (build `0.1.7592`, non-elevated Capture Engine, WGC CFR 120 fps, Track 1 = 22 app-audio sources including `FortniteClient-Win64-Shipping.exe` `src=6` and `Brave.exe` `src=7`, Track 2 = system + mic): recordings `r0003` (`forti_20261206T180711997Z_p7440_s2.mkv`, 819.5 s) and `r0005` (806.5 s) had Track 1 completely silent until the final ~30 s, while `r0002`, `r0004`, and `r0006` had healthy game audio on Track 1.

Decisive evidence from `media_r0003_7440.log`, `media_r0005_21676.log`, `media_r0002_22824.log`, and `media_r0006_464.log`:
- Two independent bugs combined:
  1. **Process liveness false negative on `ERROR_ACCESS_DENIED`:** `Brave.exe` PID `4136` (a 7-process tree running with restricted access relative to non-elevated Capture Engine) was discovered via `CreateToolhelp32Snapshot` and captured by WASAPI process loopback, but `AppAudioCapture::IsProcessRunning(4136)` called `OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, 4136)` and treated `NULL` (`ERROR_ACCESS_DENIED`) as process exit. After three 500 ms checks (~1.0 s), it declared `Target process 4136 exited`, queued ordered `EndOfStream`, exited the disposable worker, and immediately spawned a new worker for the exact same PID `4136` (`771` recycles in 14 min in `r0006` until a larger non-elevated `Brave.exe` tree PID `1452` appeared).
  2. **Track bootstrap / two-owner epoch-reset deadlock:** in `r0003` and `r0005`, `src=7` (`Brave.exe`) delivered `708` / `818` post-start samples (`< 1200` = 25 ms priming threshold), immediately hit ordered `EndOfStream`, and generation 2 published `epoch=4294967297->8589934593`. `AudioLoopPollSource` stopped polling `src=7` until Pull drained those `708`/`818` samples and acknowledged the epoch reset; meanwhile `PullTrackBootstrap` kept waiting for `src=7` to reach `1200` samples and cover `targetSamples`, returning `[PullAudio] Track 1 bootstrap pending` every second for 13+ minutes while `src=6` (`Fortnite`) stayed at `encodedCursor=0` and overwrote its 30 s ring (`1440000/1440000`). Only stop-time `forceDrain` finally forced Track 1 bootstrap, trimming `37,954,346` (`r0003`) / `37,365,415` (`r0005`) oldest samples as owed silence and leaving only the final ~30 s of game audio. (`r0002` only avoided deadlock by luck because `src=7` buffered `1863 >= 1200` samples before `EndOfStream` and Track 1 bootstrapped at `target=160 <= 1863`.)

Invariants and fixes (build/test pending — recompile deferred by user):
- **Closed epochs never block bootstrap, live pulls, stop catch-up, or shared startup rebase:** `ce::audio::IsAudioSourceEpochResetPending` plus `appCaptureRouteEnded` define `sourceEpochClosed`. `IsSourceStartupPrimed`, `IsSourceBootstrapReady`, and `IsSourceBootstrapTimelineReady` accept `sourceEpochClosed=true` immediately; `ShouldTreatClosedEpochSourceAsSilence` lets `PullTrackGapAndBuffer`, `PullTrackEncodeSources`, and `GetFinalCfrSourceCatchupStatus` drain a pending-epoch-reset source's partial tail without deferring, late-live holding, or counting an underrun; `ShouldSourceParticipateInSharedStartupRebase` excludes closed epochs and `TrySelectSharedStartupRebase` retries on `EndOfStream`/epoch-reset and bounds absent-participant waits at `250 ms` (`ShouldBypassAbsentSharedStartupRebaseParticipants`).
- **Bounded CFR bootstrap wait without trimming:** `ShouldReleaseStalledBootstrapSource` releases a non-closed source that stalls bootstrap past `kMaxCfrBootstrapWaitMs` (`500 ms`) without trimming buffered audio; `IsOptionalUnstartedAppAudioSource` treats a still-`!timelineValid` app source as optional once `sourceBootstrapComplete` is true. `[PullAudio] Track N bootstrap pending` now logs `blockerSrc`, `process`, `tl`, `primed`, `syncPending`, `ended`, `epochPending`, `realBuf`, `tlBuf`, and `req`.
- **Access-denied liveness fallback:** `ce::process_loopback::EvaluateProcessLivenessProbe` and `AppAudioCapture::ProbeProcessLiveness` fall back to `CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0)` (`entry.cntThreads > 0`) on `ERROR_ACCESS_DENIED` instead of declaring exit, log the fallback once per capture, and include `openErr` on genuine exit misses.
- Sources and tests: `mediaengine/audio/audio_sync/{packet_clamp_and_drift,source_silence_policy}.h`, `mediaengine/engine/mediaengine_audio_{pull,pull_encode_sources,loop_poll,thread}.cpp`, `mediaengine/audio/{process_tree_selection.h,app_audio_capture.h,app_audio_capture.cpp,app_audio_capture_loop.cpp}`, `tests/test_audio_bootstrap_liveness.cpp`, `tests/test_audio_capture_source.cpp`, `tests/test_process_tree_selection.cpp`.

## Native AAC NMR retry hang and repair (2026-11-07)

Session `20261106_223450`, build `0.1.7441`, recording r0005: video/audio encoding stopped
at about 306.4 s, eleven minutes before the stop hotkey. Two dumps, at 23:59:38 and
00:07:07, retain the same AAC encoder `samplesCount=14708736` (306.432 s at 48 kHz).
The busy encoder thread remains in `avcodec_send_frame`, through `aac_encode_frame`,
`search_for_quantizers_nmr`, `nmr_solve_group` and band-cost quantization. The original
dump's outer `aac_encode_frame::its` counter is 1,495,662; `lambda=FLT_EPSILON`.
This is a non-converging encoder retry, not slow trailer writing. The particular
signal/quantizer decision that first exceeded the frame budget remains unproven.

The archived matching CE PDBs resolve the stop handler to `DetachFromSharedLiveState`
-> `MediaEngine_SetSharedMem`. Its recursive mutex is owned by the busy encoder thread;
the WGC timing getter also waits on it. Stop therefore never reaches acknowledgement
or finalization, while independent audio/duplication workers continue. The controller
reports the five-second reply timeout, and the recording manifest never gains
`media_finalized`. Source anchors: `mediaengine/audio/audio_encoder_encode.cpp`
(`avcodec_send_frame`), `mediaengine/engine/mediaengine.cpp` (`MediaEngine_SetSharedMem`),
`captureengine/media/media_main_recording.cpp` (`DetachFromSharedLiveState`), and pinned
FFmpeg `libavcodec/aacenc.c` (hard-overflow retry and lambda floor).

At the time of this investigation the installed FFmpeg reported `fb30650940`, matching the then-current
`FFMPEG_SOURCE_REF`. The release source is now the upstream `n9.1` tag (commit
`74e4393595cf2b5857f0da925c4e0dd74ea306e5`), and the native `AudioEncoderContractTest` plus
`AacNmrRuntimeTest` verify the NMR options against the opened encoder. A newer CE build alone does not
establish a fix for the original hang.
Upstream checked 2026-11-07 at master `e196e57ca225a98654e482806fa714facd232b57`:
both `aacenc.c` and `aaccoder_nmr.h` were byte-identical between the then-current pin
and master; their path histories had no commits after that pin. The existing VBR legality fix
therefore does not constitute a newer fix for this CBR failure.

The dump confirms NMR `options.rc=0`, `rc_gl=1`, and internal `lam_rc=10000` while
the outer lambda is at its floor. In `nmr_solve_group`, VBR's final legality path can
remove highest bands if the coarsest candidate grid still exceeds its bit budget;
the CBR reservoir path only re-solves to its lambda rail, then continues. This is a
concrete gap addressed by patch 0007 below. Legal allocation must converge after
all spend/slew/PNS changes while preserving sample counts and PTS. A generic retry
limit alone is containment.
CE's wrapper cannot cancel a CPU loop inside `avcodec_send_frame`; the observed ACK
blocking also needs ownership-safe detachment, not simply ACK before detachment
(the next recording may reuse the shared mapping). Public source anchors:
[AAC retry loop](https://github.com/FFmpeg/FFmpeg/blob/e196e57ca225a98654e482806fa714facd232b57/libavcodec/aacenc.c),
[NMR allocation](https://github.com/FFmpeg/FFmpeg/blob/e196e57ca225a98654e482806fa714facd232b57/libavcodec/aaccoder_nmr.h).

Patch `tools/patches/ffmpeg/0007-aac-nmr-bounded-frame-legality.patch` supplies one
final CBR/ABR/VBR budget repair after PNS, run only when trellis bits exceed the cap
the mode already solved against (CBR reservoir: plain hard cap; VBR/ABR/bisection:
minus the side estimate). PNS stays in the side estimate as upstream counts it, so
frames within the cap keep every upstream decision (outer lambda now resets after an
overflow frame instead of staying reduced). Repair ladder: re-fit the current
window, reopen the full coarse range and refine, then remove highest-frequency bands
keeping chain anchors. Re-fits bisect up to lambda 1e18 (lam^2 must stay finite in
`nmr_solve`) and keep the last lambda proven to fit: the dump's frame railed at the
solver's 1e4 rail with 15,699 spectral bits in one short-window channel because
distortion still outweighed bits there, so coarser legal quantization was never
reached. The outer NMR loop checks the decoder buffer and strict-rate bound against
the final packet size including the end marker and byte padding. It shrinks lambda
by at least 10% per retry and restores in-place coefficients and the NMR rate-control
history from before the attempted frame. Static curves and pair-search scratch stay
in place. Only an accepted pass advances rate control. After 32 passes it
writes a decodable silent packet using only mandatory syntax. An impossible strict
bound can be below that minimum. The metered fallback log includes the rejected
size, final size and bound. Returning an error makes libavcodec skip `frame_num++`
and leaves the frame in its `AudioFrameQueue`,
so every later packet would be stamped one frame early while CE records a hole at the
original position (about 21 ms of A/V offset for the rest of the track).
Real-codec evidence (2026-11-07): `AacNmrRuntimeTest.NearCapCbrTakesTheLegalityRepairAndStaysLegal`
(288 kbps mono CBR, 160 frames of gated noise) logged 8 metered re-fits (128-255
events), no reopen, no removal. `UnreachableStrictBoundEndsInSilentFramesInsteadOfAHang`
(an upstream infinite loop) produces decodable all-zero frames. Every runtime case
decodes its stream; the 16 standard configurations need no silence or removal.
Mutation: disabling the final repair and restoring the error return made mono ABR
160 kbps and the near-cap CBR run miss a legal frame within 32 passes, so synthetic
content does reach the non-converging state; the reopen and removal steps are only
covered by the injected-policy tests. `AAC NMR` diagnostics bypass CE's generic libav sampler, and
`MediaEngine_SetLogCallback` re-asserts CE's process-global libav sink.
The original waveform plus its complete encoder history has not been replayed.
The unpublished MKV retained AV1 video and two AAC tracks; recovery/content validation
is separate from proving the hang. Do not delete staging output or claim the missing
post-hang interval can be recovered. See [recording-output-paths.md](recording-output-paths.md).

CE also replaces per-engine/encoder raw routes with instance-owned `RecordingMemory`
(`common/capture/recording_memory.h`). `MediaEngine_DetachSharedMem` snapshots and
retargets under the same exclusive publication barrier, without `apiMutex` or
`muxMutex`. Mutable publications take short shared guards; codec/GPU/log work stays
outside them. Read pointers are const; late texture initialization cannot restore
the live route. The instance lease pins the route; the host retains both mappings
and the pixel buffer until workers join. The inject ingest/ring handover still
precedes detach; this API does not make unrelated GPU or ingest operations cancelable.
Tests hold the codec mutex while detach returns, refresh a stale seed only after an
old publication ends, and prove late writes cannot modify the next recording.
The package-private media DLL export is loaded/cleared with the rest of its exports;
the public `cengine` ABI and shared mapping layout are unchanged. See
[process-ipc.md](process-ipc.md#recording-detachment-publication-barrier-2026-11-07).

## Live profile exclusions (2026-10-31)

`process_loopback_session_policy.h` resolves process-tree ownership before session-qualification recovery.
`app_audio_capture_session.cpp` rechecks exclusions on render-session notifications, including qualified bindings
that already observed audio; `app_audio_capture_loop.cpp` also checks the notification generation within a buffer
drain. A revoked root closes its epoch and uses the existing clean disposable-worker recycle, so the next worker
selects another eligible tree or remains monitoring. No new process polling or retry delay is added. Activation
revalidates the same ownership against its fresh process snapshot before opening a client. Live validation retains
an eligible active root even if a larger independent tree starts. Diagnostics distinguish ownership revocation
(`Active process tree no longer owns its audio`, with excluded/overlap/unresolved counts) from first-session rebinding.
`ProcessLoopbackSessionPolicyTest` covers new excluded descendants, alternate roots, unresolved paths, unrelated
trees, and the existing PID/pre-session contract. Real recording content across this transition remains hardware validation.

## Process-loopback COM lifetime (2026-10-27)

`AppAudioCapture::StartByPID/StartByName` acquires a shared `CaptureApartment` lease using
`CoIncrementMTAUsage` before starting any threads or activation. `Stop` joins capture and session
monitor threads, stops/releases the client, and only then releases its lease. The cookie can be
released on a different thread; an STA caller keeps its existing apartment. Each `ActivationHandler`
shares the lease until its destructor has released any late, unclaimed client, including activation
cancellation and timeout. A separate worker-main apartment guard would duplicate this ownership.
`BeginAsyncStartForPID` checks `shouldStop` under `startMutex` so a monitor that already selected
a target cannot launch a new activation after `Stop` has reaped the prior future.

Root cause established from session `20261026_234233` (0.1.7352): 14 worker AV exits, with all ten
available WER dumps showing `AudioLimiterAPO::~AudioLimiterAPO` / `CLoopbackMixer::Cleanup` against
an unloaded `audioeng.dll`. The main thread was in `AppAudioCapture::Stop` -> `ReleaseClientInterfaces`
-> `IAudioClient::Stop`. Both other MTA owners had already joined and uninitialized COM. Initializing
a new MTA in `ReleaseClientInterfaces` could not preserve objects from the old apartment.
Microsoft symbols and matching archived CE PDBs resolved all ten dumps. All 11 recordings still
reported healthy finalization and post-mux track-duration deltas of 0-1 us; those verdicts do not
establish that a worker shut down safely or that source content never stalled.

`AppAudioApartmentTest.*` runs in isolated children so unrelated tests cannot keep an MTA alive.
Its monitoring, departed STA caller/cross-thread stop, and restart regressions failed before the
fix. Logs bracket the capture lease (`MTA retained...`, `Capture cleanup complete...`) and report
outstanding activation owners once per capture lifetime; existing client release logs remain.
Sources: `mediaengine/audio/app_audio_capture{,_activation}.cpp`, `app_audio_capture_internal.h`,
`tests/test_app_audio_apartment.cpp`. The disposable worker boundary remains in place.

The optional `DISABLED_ProcessLoopbackProbe.Orchestrate` accepts `CE_PROBE_VARIANT` and
`CE_PROBE_CYCLES`. Product variants are `captureengine_capture`, `captureengine_reuse`,
`captureengine_worker` and `captureengine_cancel`; these run without the probe's old ambient
MTA. Stable renderers must deliver data every cycle. Session-churn runs count no-stream cycles
separately and must exercise at least one active stream. The worker variant also requires
clean transport exit for active streams. Child crashes/timeouts now fail the parent test;
scoped child/job handles reap every process, including assertion failures.
Validation on Windows 10.0.26300: 30 cycles per product variant and renderer mode (360 attempts),
328 with audio and 32 no-stream cycles during deliberate session churn; every stable-source
cycle delivered audio and all children exited without a crash. Cancellation also exercised
90 immediate stop requests before the subsequent capture. These are short renderer probes,
not a repeat of the long game recordings.

## Packet boundary and startup ownership (2026-10-12)

Ingest and pull own independent continuous packet-boundary fades. A first packet
straddling recording start joins shared startup alignment after trimming; wholly
old packets cannot anchor it. The accepted VFR origin and backend-specific content
delay follow the current capture epoch. Source anchors and regressions:
[transaction and retirement invariants](transaction-and-retirement-invariants.md).

## Audio-worker owner lifetime (2026-10-12)

Each `ProcessLoopbackCapture::WorkerInstance` owns a non-inheritable Windows job with
`JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE`. `LaunchRestrictedChildProcess` accepts an optional job
and installs `PROC_THREAD_ATTRIBUTE_JOB_LIST` together with the existing restricted handle list,
so the audio worker is already assigned before executing its first instruction. Closing the
media process's last job handle reaps its worker automatically, including media crashes and
forced controller shutdown. Normal stop still drains worker packets and waits for ordered exit;
retired generations keep their own job until ordinary retirement, preserving restart behavior.
Creation or job-assignment failure refuses the worker with its native error; it never silently
starts an unowned child. Callers without an ownership job retain their original launch behavior.

Phase 2 (2026-10-20, DR-43): the worker stays a process in both helper modes; the job's owner is
then the client process that hosts the media role. The worker executable is the role host named in
`MediaEngine_Create`'s descriptor (the package's `captureengine.exe`), not `GetModuleFileNameW(nullptr)`,
which in-process would have relaunched the client itself with worker arguments.

Evidence: the 2026-10-12 failed inject session left 15 inactive process-loopback workers after
their media parent exited. They were confirmed against parent identity, role and creation time,
then removed locally. `ChildProcessOwnerJobTest` launches bounded real Windows children, verifies
job membership before a suspended child executes, checks owner-close termination with/without
inherited transport handles, normal owned/unowned exit and invalid-job refusal. No sleeps or
system-wide job policy are used. Source anchors: `common/platform/restricted_child_process.*`,
`mediaengine/audio/process_loopback_capture.cpp`, `tests/test_child_process_owner_job.cpp`.

Primary sources:
- `common/config/config.h`
- `common/config/config.cpp`
- `mediaengine/audio/audio_capture.cpp`
- `mediaengine/audio/app_audio_capture.cpp`
- `mediaengine/audio/audio_recovery_policy.h`
- `mediaengine/audio/audio_time_utils.h`
- `mediaengine/audio/audio_resampler.cpp`
- `mediaengine/audio/audio_encoder.cpp`
- `mediaengine/audio/process_loopback_capture.cpp`
- `mediaengine/audio/process_loopback_protocol.h`
- `mediaengine/audio/process_loopback_protocol_types.h`
- `mediaengine/audio/process_loopback_worker.cpp`
- `mediaengine/audio/process_tree_selection.h`
- `captureengine/media/process_loopback_worker_host.{h,cpp}`
- `mediaengine/mediaengine_impl*.cpp`
- `mediaengine/mux/matroska_timing.h`
- `mediaengine/video/video_encoder.cpp`
- `tests/test_config.cpp`
- `tests/test_audio_encoder.cpp`
- `tests/test_audio_resampler.cpp`
- `tests/test_audio_sync_utils.cpp`
- `tests/test_audio_time_utils.cpp`
- `tests/test_audio_capture_source.cpp`
- `tests/test_audio_mux_integration.cpp`
- `tests/test_process_loopback_protocol.cpp`
- `tests/test_process_tree_selection.cpp`
- `tests/test_audio_ring_buffer.cpp`
- `tools/analysis/analyze_capture_av.py`
- `testapp/av_sync_stimulus.h`
- `testapp/dx12_av_sync_test.cpp`
- `tools/analysis/analyze_av_sync_stimulus.py`
- `tools/analysis/run_av_sync_matrix.py`
- `tests/test_av_sync_stimulus.cpp`

## Summary

### Atomic reset, epochs, and process-loopback isolation (2026-07-14)

Audio startup/reset is one generation-numbered command acknowledged by the audio worker, every physical source/route, track mixer, encoder FIFO, ring, resampler, QPC cursor, and drift estimator. The video side cannot commit frame zero until that generation is fully acknowledged; the first successful video encode commits the shared audio/video anchor. This replaces independent bootstrap flags that could leave track 2/3 processing a preserved pre-anchor backlog while track 1 had already joined the new timeline.

Every successful WASAPI activation—system loopback, microphone, and process loopback—starts a new epoch. Capture queues carry ordered `EpochStart`, data, and EOS records. A process-loopback activation commits its start marker before the capture thread can publish data, and the thread-launch path cannot clear that marker. Mid-stream recovery closes the current epoch before starting the replacement client; failed retries remember that the old epoch is already closed and cannot enqueue a duplicate EOS. Old and new generations may coexist until the old tail is consumed; owner acknowledgement is what permits retirement. Format, packet position, latency, drift, resampler, and timeline state never cross an epoch. A source that is closed, not yet started, or past ordered EOS contributes expected timeline silence and is not reported as an underrun. Unrelated playback applications starting/stopping on an unchanged system mix endpoint are ordinary content changes, not endpoint epochs.

Each unique process-loopback capture runs inside a private disposable `captureengine.exe --process-loopback-worker` process. CaptureEngine dispatches that exact first argument before normal configuration, logging, crash, singleton, or `ProcessMode` startup; malformed worker commands fail instead of falling through to Controller mode. Protocol 4 uses a shared descriptor SPSC ring plus a variable-length byte ring, not fixed 256 KiB packet slots. The byte ring is sized from the validated requested format for 30 seconds of retention plus one maximum legal two-second packet; 32,768 descriptors cover the same retention at a 1 ms packet cadence. The only inherited events are data and stop—there is no space event. Every committed record is checked for type, payload bounds/wrap, format, alignment, flags, epoch, and lifecycle zero-payload semantics. Producer and consumer each own generation-bound, single-thread endpoint state with the expected descriptor/byte cursor plus current/last epoch. Only the capacity cursors cross the process boundary. Producer epoch order is validated before descriptor commit; the consumer independently validates committed order, materializes the packet, publishes the read cursors, and only then advances its private lifecycle state. Bulk discard validates the whole candidate range into prospective local state before publishing either cursors or lifecycle state. This prevents the former partial condition where shared `consumerEpoch=1` could coexist with `readSequence=0` and falsely reject the first `EpochStart` on the next read. Before producer validation, a data packet whose rate/channels/bit depth/block alignment/payload shape already match the explicitly initialized 32-bit-float WASAPI contract has only its auxiliary valid-bit/channel-mask/float metadata canonicalized to that immutable request. A block-alignment or payload-shape mismatch remains fatal. Descriptor/byte exhaustion, producer rejection, endpoint-state mismatch, or corrupt committed metadata latches fatal transport status, stops MediaEngine, and marks the recording failed; it is never converted into a worker restart with a silent audio gap. The first publisher atomically claims a fatal `PublishingFailure` sentinel, fills the exact status/stage name, descriptor/byte cursors, lifecycle/packet epoch, record type, committed sequence, and error, then releases the final status. A publisher that exits mid-evidence therefore still fails closed. Worker death/recycle outside an integrity failure, ring wrap, concurrent SPSC order, lifecycle order, discard rollback, extreme formats, and diagnostic pressure are explicit and unit tested. Reaping the disposable worker bounds AudioSes/`CLoopbackMixer` COM state to one worker lifetime while immutable packets still fan out from one physical capture to every route.

Name-based process loopback resolves a same-executable process-tree root, not the first Toolhelp snapshot match. Multi-process applications commonly place audio in a sibling utility process; activating process-tree loopback against an arbitrary renderer/child excludes that sibling even though system loopback still hears it. Resolution ascends same-name parents for every match, selects the largest independent same-name tree deterministically, and separately counts every descendant regardless of executable name. Logs expose both the same-name selection evidence and full activated-tree membership plus the first enumerated PID versus selected root.

Process loopback initializes polling plus `AUTOCONVERTPCM` first. Event mode remains only an initialization fallback because current AudioSes configurations can accept/start an event client yet deliver no packets for the entire recording. Every activation has its own first-packet qualification state and log. An unqualified event activation gets one bounded one-way polling-only reactivation after one second; the new epoch makes the disposable worker recycle, so abandoned AudioSes state cannot accumulate across long runtimes. Polling activations do not churn merely because they have not produced a first packet: a closed, paused, or not-yet-playing app is expected timeline silence.

The precise startup exception is a target render session created after an activation that has not proved a valid target-session binding. Before process-loopback activation, each disposable worker starts an MTA monitor, registers `IAudioSessionNotification` on every active render endpoint, and performs the required initial `GetSessionEnumerator`/`GetCount`/`GetSession` enumeration. A fixed bounded ring carries only session PID/generation records out of the COM callback. Immediately before `ActivateAudioInterfaceAsync`, the worker atomically snapshots both the notification generation and every render-session PID already observed. A newer session PID belonging to the selected root or any descendant requests ordered EOS and clean worker recycle when either the client is still unqualified or no target-tree session existed at the activation boundary. The second condition is essential: Windows can deliver zero-content placeholder packets before the target creates its first render session, so first-packet arrival alone does not prove attachment. A qualified client suppresses later session churn only when a target-tree session was already present at activation. The replacement worker activates after the real session exists. This applies to both PID and name capture and replaces arbitrary process-tree-growth recovery, which could churn as unrelated browser children appeared and could not recover a root process that created its own audio session later. There is no fixed startup delay, silence-duration guess, polling table, executable exception, or unrelated-session recycle. The rate-limited no-data warning and activation-boundary logs include epoch, selected mode, process liveness, packet qualification, monitor generations, and target-session evidence. Stop distinguishes `app-active-no-data` from `app-never-started`, and the analyzer emits the non-timeline verdict `app_audio_active_no_data`; exact output duration is not evidence that app content was captured. This capture/lifecycle rule is independent of WGC, DXGI Duplication, or inject video capture.

### WASAPI lifecycle and stop-tail invariants (2026-07-11)

Endpoint capture owns COM initialization, device enumeration, activation, `IAudioClient`/`IAudioCaptureClient`, start, reactivation, and release entirely on its worker thread. The controlling thread only signals, waits for the startup handshake, and joins. Reactivation is serialized with stop and every partial failure clears the capture interface before retry. Process-loopback async activation has an explicit cancellation event and does not pay the same mode-independent timeout twice.

Both endpoint and process-loopback workers validate the announced/actual frame count, endpoint-buffer bound, sample rate, checked frame-to-byte multiplication, and non-silent data pointer before allocating or copying. Allocation and queue-insertion failures are contained and logged. Queue replacement is transactional: a new packet is inserted before the oldest packet is removed, so allocation failure cannot lose both. `AUDCLNT_S_BUFFER_EMPTY` never calls `ReleaseBuffer` because no packet was acquired.

`IAudioClient::GetStreamLatency` may return `E_NOTIMPL` for a valid process-loopback client. That means client-reported latency telemetry is unavailable, not that capture initialization failed. Process loopback records this in plain language, keeps the value at zero, and continues to use the automatic render-endpoint probe as the authoritative latency model. Endpoint capture uses the same explicit unsupported/unavailable distinction and continues without client-reported latency. Neither case changes packets, synchronization, or recovery policy.

Stop performs exactly one no-wait/no-reactivation final drain of already committed WASAPI packets, bounded by the endpoint buffer (or the universal two-second packet bound when buffer telemetry is unavailable). Capture sources stop while `AudioLoop` is still consuming; a drain request/complete handshake empties their queues before the loop exits. Audio-only recording also flushes source and track resamplers and ends every exported track at one time. Any exception escaping `AudioLoop` stops producers, marks the loop stopped, completes the drain handshake, and wakes all waiters, preventing shutdown deadlock.

The audio pipeline supports separate system audio, microphone, and process/app audio sources, with each source assigned to one or more output tracks. Track format is resolved per output track before encoder creation: sample rate, channel count, channel mask/layout, codec, bitrate, and bit depth are no longer hard-coded to stereo.

Recording the same source to multiple output tracks is supported, including duplicate app-audio tracks and mixed tracks that combine system/app/microphone sources. This is a contract, not a configuration error: fixes must preserve duplicate routing and mixing rather than disabling or deduplicating sources to avoid bugs.

One physical source identity now owns exactly one WASAPI/process-loopback capture across configured sections and output routes: app identity is normalized process name/PID, while endpoint identity is source type plus normalized device ID/default endpoint. `MediaEngine::CoalesceCaptureRoutes` keeps route-local rings, resamplers, mix formats, and encoders, but `AudioLoop` copies each immutable raw packet into the follower-route queues before route-local conversion. App loopback requests the widest routed channel layout once and downmixes/converts per route; endpoint sources keep their native layout. This prevents the same microphone/app source from acquiring independent startup phases, packet queues, and QPC histories on different tracks. Diagnostics: `[AudioRoute] Capture topology`, `shares physical capture`, periodic `Fanned packet`, and the stop line with `fannedPackets`, `batchedPreStartDiscards`, and pending follower packets. A nonzero pending-follower count at stop is a failure signal.

When the shared WGC anchor opens, the audio worker removes up to 512 pre-anchor packets per source pass (more than the capture queue holds before the start) before resampling; a packet that reaches past the anchor is kept. The old one-stale-packet-per-outer-loop behavior let a large preserved startup queue remain hundreds of milliseconds behind live content, especially when every multi-track route started another physical process-loopback client. The bounded batch propagates pre-start evidence to every follower so shared startup rebase/priming semantics remain intact. `[AudioLoop] Batched pre-start discard ... nextPacket=...` distinguishes this expected cleanup from a live queue overrun.

The one narrow exception is two app-audio captures of the *same resolved process feeding the same track*. Those would sum two independent WASAPI process-loopback captures of identical audio (each with its own buffering/packet phase and per-source equalization delay) into one track, which is never desirable: at best +6 dB, in practice comb filtering / a "metallic" timbre. `MediaEngine` dedupes by `ce::audio::AppAudioTrackIdentity` (lowercased process name, or PID when nameless, plus track index): the first capture for a `(process, track)` is created; any later duplicate for the *same track* is skipped with a `WARNING`. This does NOT touch the documented contracts — the same app on track 1 AND track 2 has two distinct identities (different track index) and is preserved, and mixed system/app/mic tracks mix different identities. The runtime per-track source summary `AudioLoop: Track N sources: [...]` plus a duplicate warning surface this at a glance.

The CFR media clock remains authoritative for normal recordings. Final audio is padded by sample accounting to the final video/CFR endpoint, stream duration metadata is written from that final video duration, and per-track final deltas are logged. Enabled tracks are materialized through the encoder even when the contributing source is silent or inactive; do not rely on sparse container gaps to represent silence.

Each exported track owns an independent audio timeline cursor. Per-source counters are diagnostics and source-local stitching aids only; they must not decide the muxed stream timestamp. At the shared A/V anchor, system and microphone sources become timeline-valid immediately and contribute encoded silence until timestamped real packets arrive. App-audio sources remain optional only when CE has not seen evidence that the process is already producing audio. If process-loopback packets arrived while sync was pending, or if queued process-loopback packets are discarded as pre-start packets after the shared anchor opens, the app source must wait for the first post-anchor packet, a bounded 25 ms real-sample cushion, and enough total buffered timeline data to cover the first requested pull; otherwise a pure app track can encode an early silent notch, keep exact final duration, and move the subsequent content late. Late app packets are placed by QPC/source timestamp and overlap/drop already-encoded silence instead of delaying the whole track. This replaced the old 500 ms forced-bootstrap/backlog-trim behavior that made non-ALAC Track 3 content appear shorter even when container packet durations matched.

Live CFR consumption deliberately trails the capture edge by 60 ms on every video backend. This absorbs ordinary endpoint/process-loopback packet batching plus short CPU/encoder starvation before CE has to decide that an empty source range is real silence. It is not recorded A/V delay: encoder input for sample zero still receives PTS zero, live muxing is merely scheduled later, and stop force-drain reaches the exact common video/audio sample endpoint. The same value is the normal ring-backlog target, avoiding the former contradictory state where the drift controller expected a reservoir while settled CFR consumed at zero look-ahead.

That 60 ms is a floor, not a fixed depth (2026-07-25). Its realized headroom is only `60 ms - captureDeliveryLatencyMs`, and overrunning it used to be unrecoverable: exported silence pinned the source write cursor ahead of the capture edge, so every later packet was destroyed as timeline overlap while both cursors advanced at wall rate. The reservoir now deepens adaptively — instantly by the shortfall when a source is short but still delivering real packets, and by observed per-packet ingest headroom otherwise — up to 500 ms extra, decaying slowly when headroom is comfortable. Depth is scheduling state only: sample timeline positions, PTS, track lengths, mux endpoints, and playback rate are unchanged, and the buffered-backlog target follows the same adaptive value so the drift lane cannot fight it. See `llm-wiki/cfr-capture-sync.md` for the full policy, evidence, and diagnostics.

That ingestion reservoir must remain independent of downstream video encode latency. Inject CFR does not add NVENC lookahead, B-frame, mux, or accumulated video-pipeline delay to its expected source lead; doing so made healthy system, microphone, and app routes continuously apply the maximum `-0.05%` correction merely to build an irrelevant encoder-sized ring backlog. WGC/DXGI retain their measured screen-content lag target because it represents deliberate video playout alignment rather than encoder latency. VFR/non-CFR retains the legacy pipeline target. This split is route-agnostic and does not change capture, fan-out, mixing, resampling, codec, or finalization semantics.

A process-loopback source that first becomes active well after recording start joins live at the current track cursor, preserving only a tiny fade/cushion window. CE logs `[AudioLoop] Late app source live join ... suppressedGap=... preservedGap=... process=...` and stop summaries expose `qjoin` / `qjoinKeep`. A raw `Source primed ... lateStart=...` line is not a failure when the same source has live-join evidence; it is a failure when it means old source-local backlog was retained and later mixed into the live track. This distinction matters for duplicate process-loopback routing and late worker-process tests.

Name-monitored process loopback also handles a source that was active, exited, and later returned under a new PID (or whose WASAPI stream was re-activated). Every successful activation increments an epoch carried by ordered lifecycle/data records. The audio worker observes that epoch independently on every fanned-out route, drains the prior tail, clears route-local buffered/conversion state at the ordered boundary, and reuses the same late-source live-join policy. Resampler tail draining treats a null-input `swr_convert` that produces zero samples as authoritative completion: `swr_get_delay` may retain a small intrinsic filter delay (observed 16-17 samples) even though no tail is producible. Output, completion, and real flush errors are distinct, so an epoch cannot remain permanently unacknowledged or flood one error per CFR pull merely because of that residual counter. The same epoch rule applies to system and microphone endpoint recovery: successful endpoint activation starts a fresh epoch instead of carrying format/position/drift state through recovery. This prevents a legitimate minutes-long absence from becoming a huge packet-timeline gap, saturated ring, repeated resync, or divergent mixed/pure routes.

Bootstrap settlement is recording-lifetime state, not capture-epoch state. An ordered epoch transition resets only epoch-local `timelineValid`/`isPrimed`, format/conversion, packet, fade, and resampler state; once the exported track has settled, `bootstrapComplete` remains sticky. Clearing it while the track stays bootstrapped creates the impossible `timelineValid=1 primed=1 bootstrapComplete=0` state: sparse-source silence, bounded late-live reservoir holds, and app-backlog correction all become ineligible, so the source repeatedly blocks the track until the greater-than-two-second emergency drain emits 500 ms chunks. That lagging cursor can stamp newly consumed content early even though all exported tracks still end on the exact same sample. Pull-side defense restores eligibility if that impossible state is ever observed and emits a strict warning. Drain diagnostics use `source_bootstrap_pending` before initial settlement and `epoch_rejoin_pending` while the two-owner reset is outstanding instead of leaving stale `within_slack`. Accepted-transition logs include `bootstrapPreserved`; epoch-start/ack, old-tail retirement, live-rejoin, and any bootstrap-recovery line are the high-signal breadcrumbs. Ordinary packets and ordinary changes to the contents of an unchanged system mix do not reset anything.

Every process-loopback capture-loop exit enqueues an ordered end-of-stream marker after its last captured/final-drained packet unless stream recovery already closed that epoch. Fan-out copies that marker to all routes before route handling marks them ended. A previously-started ended route then contributes timeline silence without blocking a mixed track's live pull or final catch-up; this avoids waiting forever for a process that cannot produce another packet while still preserving its ordered tail. A later real packet/activation clears the ended state and follows the normal epoch/live-join reset. Marker diagnostics are `[AppAudioCapture] Queued ordered capture-start/end marker: ... reason=...`; downstream logs `[AudioRoute] Ordered app capture end reached`.

After bootstrap, a sparse started app source contributes silence for the requested range when it lacks buffered samples after the ingestion reservoir. It must not block the entire exported track during live pulls or final drain; an ordered ended source is the deterministic form of this rule. Before stitching every later packet, the QPC write cursor is advanced to at least the per-source exported cursor. Therefore a real packetless gap inserts only silence that has not already been exported, while a packet delivered later than the bounded reservoir overlaps/trims the already-committed range (with existing seam fades and strict diagnostics) instead of replaying stale content and shifting all later app audio. That silence rule applies only to a source that is genuinely idle: a source which has placed a real packet within the last 400 ms is LATE, and the pull holds (deepening the reservoir) instead, because exporting silence for it destroys the audio that is already in flight. Stop-time force drain loops over bounded chunks until all exported track cursors reach the video endpoint or no progress is possible, so long recordings cannot end with only one extra 500 ms pull.

### Mid-recording stream recovery (device-invalidation + silent stall)

A WASAPI capture stream can die mid-recording and, before this hardening, both capture loops would spin forever without ever producing another packet while `isCapturing` stayed `true` — so nothing restarted them and the downstream track silence-padded to the end of the recording (system audio kept working only because its endpoint was not the one that died). Two real failure modes drive this, both far more likely on per-process/app loopback (it is bound to the target process's audio-session lifecycle, unlike always-running endpoint loopback):

1. A FATAL stream error (`AUDCLNT_E_DEVICE_INVALIDATED` and the device-invalidation family): the render endpoint changed (default-device switch, driver/power event, HDMI/Bluetooth/USB-DAC reset over a long 60–70 min session). Every subsequent `GetNextPacketSize`/`GetBuffer` fails.
2. A SILENT STALL with no error HRESULT: the target app tore down and recreated its audio session (a game auto-muting on alt-tab out and unmuting on refocus); the process-loopback mixer does not reattach, so the stream stays alive but yields zero packets while the process is running and audible again.

`ce::audio` (`audio_recovery_policy.h`, pure/unit-tested) decides WHEN to re-activate: `ShouldFallbackUnqualifiedEventCapture` enforces the event-mode first-packet deadline while leaving polling silence alone; `IsFatalWasapiStreamError` classifies the device-invalidation family narrowly; `NextRecoveryBackoffMs`/`RecoveryBackoffElapsed` apply exponential backoff (base 1 s → cap 30 s) so an unrecoverable stream (or a legitimately paused app) is not hammered; `ShouldReactivateForSilentStall` only arms after the current activation delivered ≥1 packet and has been silent ≥10 s. A successful replacement that remains silent is expected timeline silence and cannot re-arm recovery until it produces its own first packet, bounding worker/AudioSes churn to one recovery per silence episode.

Endpoint `AudioCapture::CaptureLoop` re-activates its client on a fatal error while keeping the downstream track alive; a successful activation emits a new ordered endpoint epoch. Process-loopback recovery instead reaps and restarts the disposable CaptureEngine worker so its COM graph cannot accumulate in the long-lived media process. App audio additionally runs the silent-stall watchdog (endpoint loopback does not have that failure mode, so system audio gets fatal-error recovery only). The app-audio process-exit check tolerates 3 consecutive missed `IsProcessRunning` probes before declaring exit, so a transient `OpenProcess` hiccup cannot permanently kill a live capture. Per-session, rate-limited diagnostics replaced static counters that previously hid errors in later recordings.

Process-loopback teardown retains a disposable-process boundary in addition to the MTA lifetime fix above. The private CaptureEngine worker owns activation/capture/COM state, stops/releases clients while their original MTA is alive, then exits normally and is reaped. Any `crash.log` / dump remains a strict run failure; worker exit/restart and reclaimed handle/private-memory counters are the healthy lifecycle evidence.

### Read-stall and focus-mute recovery (route-local, non-destructive)

A sustained read stall or a temporarily silent source must never freeze a co-mixed CFR track. `ce::audio::ShouldSuppressBufferDeferForCatchup` keeps a track more than `MAX_GAP_SAMPLES` (2 s) behind the live target moving in bounded chunks instead of waiting forever for every sibling route to accumulate the whole catch-up chunk. Once a source has a valid, bootstrapped timeline, a packetless interval is source-local timeline silence; the mixer consumes any available real samples, zero-fills only that source's missing range, and lets other sources continue. This covers legal WASAPI packetless silence, including a game that mutes process-loopback audio while it loses focus. The missing range is not an underrun and does not reset drift compensation or increment padding-failure counters. A short route-local fade-out/fade-in protects both silence seams from waveform-phase clicks.

CFR no longer has a destructive app-audio live-edge resync. The old `ComputeCatastrophicBacklogResyncTrim`/`Skip` path could delete seconds of non-silent game audio under process-route churn even though the capture worker remained healthy. The compatibility `catastrophicResyncSamples`/`Events` log fields remain only as strict-zero sentinels for old analyzers. Real buffered audio is preserved and drained in timeline order; route-ended/packetless intervals contribute silence without blocking, and actual ring overflow/retention remains a validation failure rather than an accepted recovery cut.

For CFR capture, audio is never a recovery mechanism for WGC/inject video pressure. Live trim, source drop, overflow-protection skip, post-resample backlog trim, and broad pitch correction are validation failures rather than acceptable sync repair. A tiny source-clock-only resampler compensation lane remains for real device-clock drift after startup has settled and the timeline is healthy; it is currently capped at `0.05%`, and is disabled during force drain, startup protection, encoder-bottleneck shortfall, timeline shortfall, or WGC coverage loss.

`tools/analysis/run_av_sync_matrix.py` now provides deterministic multi-track runtime coverage for the common regression shape: Track 1 is system loopback, Track 2 is process/app loopback for `dx12_av_sync_test.exe`, Track 3 mixes system+app overlap, and Track 4 is microphone when available. Tracks 1 and 2 are strict stimulus-aware checks. Track 3 is diagnostic/opportunistic because system loopback may already include the same app audio that process loopback captures, so its mixed marker phase can legitimately differ from either pure source. Track 4 is opportunistic because physical mic capture is not deterministic, but it is still recorded and reported if it hears usable marker evidence.

WASAPI capture records device-reported stream latency, device period, packet duration, buffer depth, QPC, and device position as passive telemetry, but as of 2026-06-17 it is TELEMETRY ONLY — packets are placed at the raw (system loopback) / period-center (process loopback) QPC and audio is never advanced by `GetStreamLatency`. The render→loopback A/V offset is corrected by DELAYING video content (and equalizing faster sources up to it), never by advancing live audio, and the offset itself is modeled per device-domain and auto-measured by the product-safe audio-only probe (see `cfr-capture-sync.md` UPDATE 2026-06-17/18 and `audio_latency_probe`). Process loopback still applies a half-packet timestamp bias (the measured delay above comes on top) so the packet is aligned near its temporal center rather than the WASAPI QPC edge; logs identify this as `processLoopbackPacketBias=half_period`. If the probe is blocked, scattered, or likely audible, CE logs low sync confidence and does not invent a delay.

### Track fades span pulls; device drift at placement is measured (2026-09-25)

A settled CFR pull is one video frame (400 samples at 120 fps), so any fade longer than that must carry its ramp across pulls. The track-level resume fade (50 ms after all sources were silent) and the startup fade (25 ms) now run through `ce::audio::ApplyTrackFadeIn` with `trackFadeInSamplesRemaining/LengthSamples`; the old code faded only the first pull and then stepped from ~0.17 to 1.0. The resume fade is skipped when a resuming source already shaped its seam this pull (`AudioSource::fadeInAppliedThisPull`, set by the underrun-recovery, packet-boundary and startup-join fades), avoiding a squared fade. Source fades on freshly resampled output live in `MediaEngine::ApplyResampledChunkFades`; the drop crossfade ramp equals the armed `kRuntimeDropFadeSamples` (it used to start at 60%). The VFR post-resample backlog trim crossfades the new backlog front from `lastEmittedFrame` in place (`ApplyAnchoredCrossfadeIn`) instead of fading appended samples.

`AudioEncoder::Flush` first drains the intake rate converter (`DrainIntakeResamplerTail`, clamped to the recording end); 44.1/96 kHz tracks used to end on ~16 padded-silence frames.

### First-packet startup placement: late and early first packets (2026-10-09, validated on hardware 20261009_203546)

The 150 ms startup window (`ComputeStartupAwarePacketTimelineAdjustment`) tolerates 192 samples of placement error and silently ignores overlaps below 240. For a source's FIRST packet that left its QPC phase offset (process loopback: 1-4 ms, half-period bias included) unplaced, so the content ran early for 150 ms and the steady slop then inserted the gap as hard silence mid-signal: a 2-3 ms dropout with a 64-sample fade-in at exactly timeline sample 7200, audible as a tick/crackle in the app-audio track (decoded evidence in `log/recent.md`, 2026-10-09). Now `firstTimelinePacket` passes through: a first-packet gap above the steady slop (48) is written as leading silence immediately. Invariant: no gap/overlap correction larger than the steady slop may be deferred past the first packet by the startup slop except jitter on later packets. Diagnostics: `[AudioLoop] Startup first-packet gap placed at the start` (gaps below 5 ms; larger ones keep the `Packet timeline adjust` line) and `AppDiag place` showing gapTotal from the first line. The mirror case is the first packet LEADING the recording start (the pre-start discard keeps packets within 5 ms of it): `packet.qpcPosition < recordingStartSystemQpc100ns` skipped stitching entirely, so the packet was written raw and the NEXT packet saw a 238-sample overlap that the startup slop suppressed until 150 ms, where the steady slop deleted it as one splice (session 20261009_201855 Fortnite, `AppDiag place src=5 placed=242 writeCursor=480`, later `overlapTotal=238`; decoded Track 1/Track 2 alignment -307 -> -69 samples at sample 7200, click score 14.7 vs 4.3 floor). `ComputePreStartHeadTrim` (`source_silence_policy.h`) now drops the pre-start head of a first packet before stitching and places the rest as a packet starting at the origin (fade-in applied; a packet entirely before the start is dropped and the timeline stays unstarted so the next packet is the first). A microphone with a latency-equalization delay hit the same bypass: its delay became a mid-signal gap after its first packet (`Packet timeline adjust src=1 gap=1391 written=1871`) instead of leading silence. Diagnostics: `[AudioLoop] Startup pre-start head trimmed src=... lead=... samples`. Invariant: every first packet is stitched against the origin, whichever side of it it starts on; `tests/test_audio_startup_first_packet_gap.cpp` replays both signs.

### Placement drift lane: device-clock drift is bent, not cut (2026-10-09, run pending)

Evidence that closed the open question above (session 20261009_181916, 290 s WGC, AAC): `[STOP AUDIO PLACEMENT]` reported system loopback `driftPpm=-28.10` (5 overlap events, 392 samples) and microphone `-24.59` (7 events, 343 samples), zero gap events: each time the QPC placement error crossed the 1 ms slop (`ComputeStartupAwarePacketTimelineAdjustment`) the packet's leading 49 (mic) / 79-82 (loopback) samples were deleted behind a 1.3 ms fade-in, roughly once per 40-60 s per source. Track lengths and sync were exact; the cuts were the only CE-attributable audio imperfection in the recording. The Tier1 pull-side lane could never see this drift (placement keeps the ring QPC-aligned; its ring-level input also has an 83 ms deadband).

Fix: `audio_sync/placement_drift_policy.h` (`PlanPlacementDrift`, called from `AudioLoopCommitSource` per packet). For sources in steady state (`!firstTimelinePacket`, no late join, packet start >= 150 ms, write cursor not pinned to the exported cursor) a seam error of 1-5 ms that persists for 3 packets with one sign is left in place (no overlap trim, no silence insertion) and removed by a first-order lane (time constant 10 s, `swr_set_compensation(delta, 10 s)` on the intake resampler `src.resampler`, delta clamped to +-0.05% = +-240 per 10 s, slew <= 24 per 250 ms update). At 28 ppm that is ~0.05 cent. Under the gain alone the seam error settled at ~13 samples (0.28 ms, 1.4 ms at 140 ppm); since 2026-12-18 the lane also learns the drift (`learnedDelta`, 40 s) and the remainder goes to zero. Seams > 5 ms are real discontinuities and keep the cut/insert path (`laneHardSeams`). Until 2026-12-20 a seam as long as its packet counted too, which only ever met packets under 5 ms: the few samples left over when a program changes to its fresh stream (session 20261220_134054: one hard seam right after `renewal 2`, with `laneMaxSeamErr=55`, `gapEvents=0`, `overlapEvents=0`, so only the count was wrong there); app-audio sources were left out until 2026-12-18 and take part since then (whole missing packets still become silence); an isolated jittery timestamp never engages the lane; a failed `swr_set_compensation` disables the lane for that source (`laneDisabled=1`) and the legacy path owns the seams again.

Measured facts (tests `PlacementDrift*`): `swr_set_compensation` on the same-rate (microphone) resampler forces the resample engine on mid-stream without a click (worst sample step equals the sine's own slope even when engaging at a waveform peak) and without shifting content, but holds back the resampler's half filter (16 samples = 0.33 ms) once. Until 2026-12-18 the lane took these for missing samples and shifted the source 0.33 ms late for good; `AudioLoopCommitSource` now places a block by what the resampler still held (`blockQpc100ns`); the 192 kHz loopback resampler already resamples, so engaging adds nothing there. A positive delta adds samples (device slower than QPC). Diagnostics: `[AudioLoop] Placement drift lane engaged|update ...` (first engagement, then >= 12 ppm changes at most every 5 s) and the extended `[STOP AUDIO PLACEMENT] ... laneEngaged laneDisabled lanePpm laneUpdates laneOverSlopPackets laneHardSeams laneMaxSeamErr`. Expected on a repeat of the 290 s recording: `overlapEvents=0` for sources 0/1, `lanePpm` near the old `driftPpm` (about -28 / -25), `laneHardSeams=0`. Open: the loopback seam sizes (79-82 samples, constant) suggest coarse timestamp quantisation; the lane tolerates up to the 5 ms window (modelled with an 80-sample quantum in `CoarseQuantizedTimestampsDoNotCauseCutsOrRunaway`), real hardware confirmation pending. A real stall that exceeds the budget (> 500 ppm sustained) still falls back to cuts by design.

## Config Semantics

- `[Audio]` is the base policy for audio-derived sections.
- `[SystemAudio]`, `[SystemAudio.N]`, `[Microphone]`, and `[Microphone.N]` inherit `codec`, `bitrate`, `sample_rate`, `bit_depth`, and `downmix` from `[Audio]` unless the section overrides them. New application audio uses `audio_enabled` plus optional `audio_track`, `audio_codec`, `audio_bitrate`, `audio_sample_rate`, `audio_bit_depth`, `audio_downmix`, and `audio_capture_latency_ms` inside the matching named `[Profile.*]`; its process comes from the profile's `process` / legacy `ProcessName`. Legacy `[AppAudio.N]`, system-output keys in `[Audio]`, and numbered `[Audio.N]` sections remain supported.
- Named profile audio is dynamically enumerated and is not capped at eight sources. If numeric `[Profile.N]` contains `audio_enabled`, that profile-local setting is canonical for legacy audio slot N, including `false`; `[AppAudio.N]` is consulted only when the corresponding numeric profile omits `audio_enabled`. Profile audio values are read literally while all profiles are enumerated, so the currently matched process override cannot leak one profile's audio values into another.
- `downmix=true` forces the track output layout to stereo and resamples/mixes all contributing sources to stereo before encoding.
- `downmix=false` preserves the main source layout for that track. System/app audio is the main source when present; mic-only tracks use the mic layout.
- `sample_rate=default` resolves to 48000 Hz. Explicit 44100, 48000, and 96000 are respected where the codec supports them. Opus always resolves to 48000 Hz and logs the adjustment.
  - **Strict validation (no crash on bad config):** a `sample_rate` value must be `default`/empty or a pure positive integer. `LoadConfig` (`config.cpp` `NormalizeSampleRate`) normalizes anything else (e.g. `48kHz`, `-1`, overflow) to `default` and logs `[Config] Invalid sample_rate ...`. The three encoder-side parse sites (`mediaengine_impl.cpp ParseAudioSampleRate`, `audio_encoder.cpp`, `video_encoder.cpp AddAudioStream`) use `ce::audio::ParseSampleRateOr` (`audio_time_utils.h`, unit-tested) as defense-in-depth — it never throws (the old `std::stoi` threw `std::invalid_argument`/`std::out_of_range` on a hand-edited typo and terminated encoder init).
- `bit_depth=default` resolves to 24-bit for PCM, ALAC, and FLAC. AAC and Opus ignore output bit depth because they encode from the float mix path. ALAC carries 16 and 24 bits per sample only: `ResolveCodecPolicy` clamps a requested 32 to 24 and logs `[AudioEncoder] ALAC has no 32-bit mode; recording 24-bit` (`audio_encoder_internal.h`), and the Web UI withholds the option while ALAC is the codec (`frontend/webui/assets/layout/settings_layout.json`, `depends_on.omit`). FLAC reaches 32 bits because `mediaengine/audio/audio_encoder.cpp` sets `strict_std_compliance = FF_COMPLIANCE_EXPERIMENTAL`; without it FFmpeg's encoder rewrites anything above 24 to 24 with a warning. PCM's 32-bit path is `pcm_f32le`, i.e. float, where FLAC writes integer.

### Override invariant (reserved selector keys)

`[Profile.*]` override sections (and legacy `[App.*]` aliases) are matched to the running process by their `process` / `ProcessName` key, and `LoadConfig` then resolves qualified override keys from the matched section. Profile-local `audio_*` fields are a separate literal namespace and do not use this fallback. For legacy `[AppAudio.N]`, the fallback must NOT apply to the reserved selector keys themselves: `IsReservedOverrideSelectorKey` excludes bare `process` / `processname` so they cannot leak into another section's same-named key. Before this guard, an `[App.2] Process=<running game>` override rewrote *every* `[AppAudio.N] process` to the running game, collapsing all app-audio sources onto one PID and summing three identical captures into a track, which produced comb-filter "metallic" audio (Strange Brigade, build 0.1.4186). The explicit compatibility form `AppAudio.N.process=...` still overrides; only the bare reserved key is excluded. Diagnostics log the matched profile and each resolved application-audio source. Regression coverage is in `tests/test_config_override.cpp`.

## Codec Policy

- `pcm` is an alias, not an FFmpeg encoder name. It resolves to `pcm_s24le` by default, `pcm_s16le` for `bit_depth=16`, and `pcm_f32le` for `bit_depth=32`.
- `opus` resolves to `libopus`, sets `application=audio`, uses 48 kHz, and does not fall back to FFmpeg's native Opus encoder.
- AAC and Opus treat configured bitrate as a stereo quality target: mono/stereo use the configured Kbps value, 5.1 scales by `* 3`, and 7.1 scales by `* 4`.
- ALAC and FLAC honor the resolved bit depth where the encoder supports the matching sample format.
- Channel-layout fallback: a codec advertising a fixed supported-layout list (`AVCodec::ch_layouts`) is validated before `avcodec_open2`. If the resolved track layout is rejected, `AudioEncoder::Init` remaps it (`CodecSupportsChannelLayout`/`PickSupportedChannelLayout`): a same-channel-count supported layout is preferred and applied as a RELABEL (the resampler keeps emitting the original layout via the unchanged `outputChannelMask`, so every channel's samples pass through and only mismatched position labels change), otherwise it downmixes (retargeting `outputChannelMask`/`outputChannels`). This exists because ALAC supports `7.1(wide)` (FL FR FC LFE BL BR FLC FRC) but NOT plain `7.1` (…SL SR, mask `0x63f`): an 8ch/7.1 default endpoint previously failed `avcodec_open2` with EINVAL (-22) on EVERY track, dropping the whole encoder set and producing a recording with NO audio. Now ALAC stores the 7.1 data in its 7.1(wide) slots; all 8 channels are preserved. Unit coverage in `tests/test_audio_encoder.cpp` (`AlacSevenPointOne*`).
- AAC and Opus do not receive arbitrary short final frames; finalization pads to codec frame boundaries and relies on sample accounting plus `AV_PKT_DATA_SKIP_SAMPLES`/trailing metadata for the effective duration.

Each opened encoder publishes an `AudioCodecRuntimeContract` containing the actual encoder, sample format/rate, channel layout, frame size/capabilities, initial padding, final-frame policy, and Matroska delay/discard requirements. Each stop publishes an `AudioFinalizationReport` with target/real/silence/submitted/priming/padding/packet-end/decoded-sample accounting. Encoder PTS/durations, negative priming PTS, and skip metadata are preserved; start/end skip fields on the same packet are merged. Codec contexts, frames, FIFOs, and resamplers are fresh per recording, drained once to EOF on their owner thread, and destroyed rather than reused through `avcodec_flush_buffers()`.

- AAC is FFmpeg's native `aac` encoder from the pinned 9.1 release-branch revision, explicitly configured for its new NMR coder with `aac_nmr_speed=0` (slowest/best-quality mode). Initialization verifies the effective private options after `avcodec_open2`; silently falling back to another coder/speed is an error. Complete fixed frames are submitted, only the terminal frame is padded, negative first-packet PTS is retained, and exact start/end discard describes the decoded target.
- Opus requires `libopus`, 48 kHz, 20 ms frames, `application=audio`, and disabled DTX. Pre-skip, Matroska `CodecDelay`/`SeekPreRoll`, multichannel mapping, and final `DiscardPadding` remain explicit.
- ALAC resolves raw bit depth before open so its magic cookie matches the coded stream, uses an exact short final frame, and validates supported 16/24/32-bit/layout mappings. The current pinned encoder resolves a requested 32-bit path to its actual supported 24-bit coded depth and reports that result rather than claiming false 32-bit output.
- FLAC resolves bit depth/block sizing before open, uses an exact short final block, validates STREAMINFO/extradata, and drains to a decoder-clean trailer. Its zero-duration EOF `AV_PKT_DATA_NEW_EXTRADATA` control packet is counted separately and is not a durationless media packet.
- PCM enforces exact block alignment for `pcm_s16le`, packed `pcm_s24le`, and `pcm_f32le`, with zero priming/padding and 64-bit byte/sample accounting.

The bundled Windows FFmpeg build includes matching decoders as well as the encoders so normal temporary-file integration tests can reopen and fully decode production Matroska output. `--skip-updates` fingerprints the local FFmpeg configuration version plus patch contents; a changed fingerprint rebuilds the pinned source even when updates are disabled. FFmpeg retains `-O3 -flto` but deliberately omits `-ffast-math`, because the NMR AAC implementation relies on defined NaN/Inf behavior.

## Layout And Mixing

- WASAPI capture probes the selected endpoint mix format and preserves `WAVEFORMATEXTENSIBLE` channel masks when present.
- Process loopback capture requests the resolved per-track channel count/mask instead of forcing stereo.
- Resampling prefers FFmpeg channel layouts derived from Windows channel masks. Unknown masks are logged and fall back to FFmpeg's default layout for the channel count.
- Mixing stays float32. Sources already matching the track layout are mixed channel-for-channel. Lower-channel secondary sources are upmixed conservatively into the resolved track layout.
- The summed mix passes through `ce::audio::ApplySoftKneeLimiter` (soft-knee at 0.9, asymptotic to ±1) before encoding. It is bit-exact for `|sample| <= 0.9` and only shapes peaks above the knee, so in-range audio (important for lossless ALAC/FLAC/PCM) is untouched. There is deliberately NO additional global `tanh` waveshaper: the previous code applied `tanh(s*1.2)/1.2` to every sample, squashing a clean 0.9 peak to ~0.66 (ceiling ~0.695 ≈ -3.2 dBFS) and adding amplitude-dependent compression/harmonic distortion to all tracks (thin/"too light" timbre). Unit coverage in `tests/test_audio_sync_utils.cpp`.
- Inactive app sources and all-silent tracks still produce full-length encoded silence when configured as an output track. Silence is fed through each codec path in bounded chunks, then packet duration/skip metadata clamps the externally visible end to the video duration.
- Per-source ring buffers are sized for CFR retention (30 s under the CFR continuity policy, ≈11.5 MB at 48 kHz stereo). App-audio sources defer this: they construct a small (1 s) buffer and grow in-place to the full capacity (`AudioRingBuffer::EnsureCapacity`, mutex-protected, only while empty) on their first captured packet (`AudioLoop`, logged as `Grew ring buffer for src N ...`). A "capture whichever game is running" profile therefore does not pre-allocate large buffers for candidate processes that never run; late-joining processes still get full capacity the moment they produce audio. `EnsureCapacity` only grows, never shrinks, and refuses to realloc while holding buffered audio. The buffer is touched only by the AudioLoop thread. System/mic sources are always active so they keep full capacity immediately. Unit coverage in `tests/test_audio_ring_buffer.cpp`. NOTE: per-source app-audio monitor threads (one per `(process, track)`) still poll ~1×/s to detect their target process appearing/exiting — required for the late-join contract; their cost is one process snapshot per second each.
- Source startup is timeline-valid, not real-sample-gated. A silent-but-started source is ready at sample 0. A late source joins by timestamp and may log a late cursor advance, but it must not shift the track cursor or cause startup trimming.
- A started app source that later goes sparse is silence-padded source-locally. Mixed tracks continue with the other sources and the shared track cursor.

## Diagnostics

- **Device names and persistent discontinuities (2026-10-28, `capture_glitch_monitor.h`):** `ResolveCaptureDevice`
  logs `Endpoint resolved: '<friendly name>' (capture|render loopback)`; the face camera logs `Camera: '<name>'`.
  `CaptureGlitchMonitor` judges `DATA_DISCONTINUITY` flags per 5 s of device position (reset per activation epoch):
  >= 10 in a window starts an episode (`WARNING: input device '...' keeps losing capture data: N ... every X ms`),
  a reminder every 6 windows, an end line, and `Discontinuity summary` at worker exit. The per-packet lines still
  stop after 8. Origin: HotS stutter traced to the face camera's mono USB mic (UAC1, 48 kHz, inbox `usbaudio`)
  flagging every 1920 frames (40 ms) - the game's Presents stalled on that clock (`cfr-capture-sync.md`).
- **Explicit device selection (audit 4, 2026-09-24):** a configured mic/output is bound to that device
  (`SelectCaptureEndpoint`, `audio_recovery_policy.h`). `ResolveCaptureDevice` no longer falls back to the Windows
  default and requires `DEVICE_STATE_ACTIVE` from `GetDevice`; an absent device leaves the source waiting (episode
  counted, degraded), and endpoint arrival clears the backoff so the `client_null` retry re-acquires it. Log:
  `Requested %s device '%s' is not available; waiting for it (no default fallback)`. `ProbeMixFormat` still probes the
  default for track-format sizing only.
- **Loss latch:** `LatchAudioOverrunLossForStop` sums `timelineStarvationDropSamples` before the stop reset;
  `audioWorkerFailedThisRecording` is set by a dying or unstartable audio worker. `AudioContentWasLost` folds both into
  both degraded decisions (`[AudioFinalization] audio content was lost ...`). An idle source sets neither.

Useful logs for this area:

- `[AudioReset]` / startup-contract generation lines identify command, per-owner acknowledgement, committed generation/anchor, outstanding owners, and any transactional abort. A video commit before every route/encoder acknowledgement is a strict fault.
- `[AudioEpoch]`, `[AudioRoute] EpochStart`, ordered EOS, and tail-retirement lines identify source type/identity, old/new epoch, activation reason, queue order, fanout route, acknowledgement, and the track cursor used for rejoin. Data before its `EpochStart`, old-tail loss, or state carried across epochs is a fault.
- `[ProcessLoopback]` worker lifecycle lines report protocol version, worker PID/generation, inherited-handle/ring identity, read/write sequence, wrap/overrun/oversize counters, restart reason, exit code, handles, and private-memory snapshots. Repeated growth across completed cycles, endpoint-state/cursor mismatch, or a producer moving the consumer cursor is a fault.
- `[Worker] Canonicalized process-loopback packet metadata ... valid=A->B mask=... float=A->B`: auxiliary metadata read from the worker's working format differed from the immutable format requested at initialization, but payload-affecting dimensions were exact and the packet remained safe to commit. The line is rate-limited to once per worker.
- `[Worker] Shared transport failure: status=N/name stage=N/name sequence=... lastError=... cursors=read/write bytes=read/write lifecycle=current/last failedRecord=... failedEpoch=... committed=... record=...`: evidence-complete transport failure. Parent fatal/exit lines repeat the same state. `ProducerPacketValidation`, `ProducerEpochValidation`, `ProducerStateValidation`, `ConsumerStateValidation`, committed-descriptor validation, and consumer/discard epoch validation are distinct. `PublishingFailure` with an incomplete stage means the first publisher exited during evidence publication and is still fatal. Any occurrence fails the recording.
- `[AudioEncoder] Codec runtime contract` and finalization lines report actual codec/sample format/rate/layout/frame size, native AAC NMR/speed, priming, submitted/real/silence/padding samples, timed/control/durationless packet counts, EOF, expected decoded samples, and protocol status. A durationless media packet, unsupported flush/reuse, or incomplete drain is strict.
- The completed-file analyzer decodes every stream to canonical float and reports exact samples, first/last content, inter-track correlation, channel identity, unexpected silence, clipping, discontinuities, and decoder errors. This evidence outranks packet metadata or `DURATION` tags.
- `[AudioLoop] Scheduling gap: gap=... maxRing=... fanoutPending=... epochPending=...` records worker-service gaps of at least 25 ms after the timeline has been committed and the one-second startup grace has elapsed. Logging is rate-limited and ends with `[AudioLoop] Scheduling summary`. These lines are contention evidence only: they do not insert silence, skip samples, reset a cursor, change MMCSS/priority, or invoke continuity recovery. Packet continuity/loss counters plus full decoded-stream analysis remain authoritative for audible-loss classification.
- `tools/analysis/analyze_capture_av.py` exposes a nonzero scheduling summary as `audio_worker_scheduling_stall` in `log_counts` without treating it alone as `ce_audio_timeline_fault`. Combine it with packet loss/overflow/underrun, decoder, waveform, and exact-endpoint evidence before attributing subjective crackle to CaptureEngine.
- `[AudioCapture] ProbeMixFormat ...`: endpoint sample rate, channels, and channel mask.
- `[AudioCapture] Started ... streamLatency=... loopback=... devicePeriod=... minPeriod=... bufferFrames=... bufferDur=...` and `[AppAudioCapture] Started ... streamLatency=... devicePeriod=... minPeriod=... bufferFrames=... bufferDur=...`: WASAPI latency/passive telemetry. `streamLatency` is no longer subtracted from packet QPC (delay-only model); the Source Sync Start lines show `wouldAdvanceQpc=` purely as the retired-behavior reference. App-audio packet logs should show `processLoopbackPacketBias=half_period`.
- `[AudioCapture] WARNING: out-of-domain WASAPI qpcPosition=... substituted with nowQpc=...`: a capture endpoint reported a QPC position outside the valid window around the live performance counter (observed: a 192 kHz loopback device emitting a first-packet position ~497 days in the future). `AudioCapture::CaptureLoop` now validates every `IAudioCaptureClient::GetBuffer` QPC via `ce::audio::SanitizeCaptureQpcPosition` and substitutes the current QPC; the raw value is still preserved on `AudioPacket::rawQpcPosition`. Throttled to 8 lines/session. Healthy positions pass through bit-identical, so any occurrence flags a driver quirk worth noting. Without this guard the bogus timestamp made `AudioLoop` request a multi-TB leading-silence `std::vector<float>` → `std::bad_alloc` → `std::terminate` (uncaught crash, exception code `0x20474343`).
- `[AudioLoop] WARNING: clamped oversized timeline gap src=... gap=... -> ... (ringCapacity=...)`: defense-in-depth bound. A single packet's leading-silence gap is clamped to the ring buffer capacity via `ce::audio::ClampTimelineGapSamplesToCapacity` (WriteRetainNew would drop the excess anyway), so a corrupt timestamp can never size a pathological allocation even if it slips past the capture-side QPC guard. With the QPC guard in place this should never fire in normal operation.
- `[AVSyncProbe] ...`: render→loopback latency self-measurement (endpoint format, marker frequency/amplitude, cache hit/miss, measured shots/spread, audibility/fallback reason). Each `shot:` line carries `stop=marker_complete|full_window|deadline|capture_error` and `shotMs=`; `measured:`/`fallback` carry the total `probeMs=`; failed shots log `shot: rejected reason=no_loopback_data|marker_not_detected`. The near-inaudible marker plays at most once per render endpoint cache key and is skipped for likely audible sample rates.
- `[AVSyncAuto] ...`: passive inputs, probe result, chosen delay, confidence (`high`/`medium`/`low`), reason, engine reload status, audio equalization, and stop summary including codec/sample state. Low confidence means no guessed automatic delay was applied.
- `[AVSyncApply] ...`: video-only correction path. WGC uses `wgc-selection-bias`; inject uses `inject-buffer-reserve` with reserve frame count and residual estimate. Audio samples and PTS remain sample-exact.
- `[AudioResampler] Initialized ...`: input/output sample rate, channels, and masks.
- `[AudioEncoder] Using codec: requested=... resolved=... channels=... mask=...`: final codec/layout policy.
- `[AudioEncoder] Opus requires 48000 Hz ...`: explicit Opus sample-rate adjustment.
- `[AudioEncoder] Silence queue ...`: tail or all-track silence is being encoded through the selected codec instead of represented as a container gap.
- `[AudioEncoder] Clamping final packet duration ...` and `Added packet end-skip side data ...`: AAC/Opus padded final frames are being exposed sample-exactly.
- `[AudioLoop] Discarding pre-start packet src=... appStartupEvidence=1`: the packet ended before the recording started; a process-loopback source already produced packets before the shared anchor, so the corresponding app source must not be treated as optional/unstarted for bootstrap.
- `[A/V START] Audio source reset ... timelineValid=...`: confirms non-app sources are valid at the shared anchor. App sources are optional only until first packet evidence; if sync-pending or pre-start process-loopback packets were seen, bootstrap should wait for post-start real samples instead of encoding a leading silent chunk.
- `[PullAudio] Track ... bootstrap complete ... forced=0 trimmed=0`: startup settled without the old forced-bootstrap/content-trim path. Any `forced=1` or nonzero `trimmed` is a validation failure.
- `[PullAudio] Source primed ... lateStart=... app=0|1`: source-type-qualified prime timing. `app=0` covers system/microphone sources and must not be treated as late process-loopback backlog; `app=1` without a matching live-join remains actionable. Historical logs fall back to `[STOP AUDIO] ... process=-|name`, and ambiguous prime-only evidence stays strict.
- `[PullAudio] App source gap silence ...`: source-local sparse app padding. Expected for a started app source with no available packet for the current track range; not by itself a failure.
- `[AudioLoop] Late source cursor advance ...`: a late packet arrived after the track cursor already encoded silence; this is explicit placement diagnostics, not a reason to move the exported track.
- `[AudioLoop] Late app source live join ... suppressedGap=... preservedGap=... process=...`: a process-loopback source first became active late and CE trimmed stale source-local backlog instead of backfilling it into the live mix.
- `[AudioRoute] App capture epoch transition ... epoch=A->B ... atomic live rejoin`: a previously active name-monitored process returned or its loopback stream was re-activated. Every routed track resets its source-local buffers and joins the current track cursor; a following oversized-gap clamp, retained-ring trim, or nonzero legacy catastrophic counter indicates a regression.
- `[STOP AUDIO] Source ... qjoin:... qjoinKeep:... process=...`: stop-time proof that a late app source joined live; `qjoin>0` with clean decoded strict markers means a later `lateStart` prime line was handled intentionally.
- `[ProcessLoopback] Worker ... exit/restart/reaped ...`: current process-loopback teardown/recovery protection for the AudioSes CLoopbackMixer crash family. Since M24 (2026-10-21) each client is stopped and released (`[ProcessLoopback] client stopped and released (stop=... flags=... released=N)`) instead of abandoned; the older `Abandoning process-loopback COM interfaces` line is historical. A companion `crash.log` or dump remains a strict failure and is the evidence the M24 verdict waits for.
- `[AppAudioCapture] Audio-session creation monitor armed ... registeredEndpoints=...`: the MTA render-session monitor was registered and primed before process-loopback activation. Registration failures or an unavailable monitor are explicit, not silent.
- `[AppAudioCapture] Process-loopback activation boundary ... targetSessionObserved=...`: the generation and existing target-session evidence captured immediately before async activation.
- `[AppAudioCapture] Target render session requires a fresh process-loopback binding ...`: exact startup-race recovery. The reported session PID matched the selected target tree after the activation boundary. `activationQualified=1 targetSessionObservedAtActivation=0` is the placeholder-silence case; ordered worker recycle should be followed by a fresh activation and target-session evidence.
- `[AppAudioCapture] FATAL stream error from GetNextPacketSize/GetBuffer: 0x... - attempting re-activation` and `[AudioCapture] FATAL stream error ...`: a device-invalidation-family HRESULT killed the stream; the loop is re-activating the client in place. Followed by `Re-activating ... (reason=... attempt=N nextBackoffMs=...)` and `Re-activation succeeded`/`FAILED`. A handful per long session (device/driver flap) is healthy recovery; a steady stream of FAILED with no success means the endpoint/process is truly gone.
- `[AppAudioCapture] Process-loopback silent stall for PID ... (N ms without packets, process alive) - re-activating`: the app went silent with no error (e.g. game auto-muted on alt-tab and recreated its session); the watchdog re-attaches. Expected to be followed by resumed `Source Sync` lines once the app is audible again.
- `[AppAudioCapture] Target process ... not found on check K/3 - deferring exit`: a single `IsProcessRunning` miss; capture is NOT torn down until 3 consecutive misses. A genuine exit logs `... exited (missed 3 consecutive checks)`.
- `[AppAudioCapture]/[AudioCapture] Stream recovery summary ...: N re-activation attempt(s), M succeeded`: end-of-session recovery accounting. Absent when no recovery was needed.
- `[PullAudio] App source catastrophic backlog resync ...`: legacy-build evidence that CE deleted buffered app audio. Current code cannot emit this line; any occurrence remains a strict failure and identifies a stale executable or regression.
- `[AppAudioCapture] Content (PID): peakAbs=... silentFlagFrames=... zeroFrames=... silent=...%`: per-window capture-content probe. `peakAbs>0` means real audio is being captured (so any track silence is downstream, not capture); `peakAbs≈0` with high silent% while the stream stays alive would indicate stuck-silent loopback content. Fortnite signals silence via `zeroFrames` (zero-content packets), not `silentFlagFrames`.
- `[AppDiag] place src=... writeMinusEncoded=... ringAvail=.../1440000 ...` and `[AppDiag] consume src=... delayMs=... targetMs=... excessMs=... realCopied=... rbAvail=... syncReady=... STARVED_WITH_RING_DATA`: app-source placement/consumption diagnostics. Ring backlog includes intentional video/reservoir delay; evaluate excess relative to the current target rather than treating absolute backlog as content desynchronization. Failure signatures include a growing excess, a ring approaching capacity, or `STARVED_WITH_RING_DATA` (audio is buffered but contributes nothing).
- `[STOP AUDIO LATENCY] Source N track=M appAudioDelay avg=..ms max=..ms targetAvg=..ms excessAvg=..ms excessMax=..ms ...`: per-source live backlog distribution, with stop-drain observations separate. Healthy buffering may spend all its time in the `300-600ms` absolute bucket when the video reservoir requests that delay. Excess, integrity counters and decoded content alignment determine whether audio actually fell behind; the absolute bucket alone does not.
- `[PullAudio] WARNING: CFR audio ring near capacity ...`: pressure diagnostic. The code preserves audio; an actual overflow/drop is a validation failure.
- `[PullAudio] WARNING: CFR post-resample backlog exceeded guard ...`: pressure diagnostic. The code preserves audio; post-resample trimming is a validation failure.
- `[STOP AUDIO] Source ... (system-inactive-no-data)`: the loopback render endpoint produced no packet during the recording. Its all-silence contribution is expected endpoint inactivity, not a ring underrun; once any packet has aligned, later starvation remains strict underrun evidence. Microphones are never covered by this exemption.
- `[STOP AUDIO TRACK] Track ... encoded=... expected=... realMixed=... fullSilence=... partialSilence=... sources=[...]`: exported-track cursor summary, including real/silence accounting.
- `[AVSyncAuto] stop_audio_source ... codec=... encodedSamples=... captureLatencyMs=... encoderReady=... streamIndex=...`: per-source final sync/codec state before encoder shutdown.
- `[StopAudio] forceDrain ... iterations=...`: stop-time drain may require multiple bounded pulls. `forceDrain incomplete` and `forceDrain made no progress` are strict investigation breadcrumbs.
- `[PullAudio] Stop force-drain backlog: drift=... forceDrain=1 (post-target backlog is excluded from output)`: retained input beyond the selected endpoint, not exported drift. It is diagnostic `audio_stop_force_drain_backlog` context. Live `forceDrain=0` extreme drift and legacy extreme-drift lines that cannot be tied to a per-source stop state remain strict.
- `[StopAudio] Source ... diff=+0 (+0.0 ms)`: final sample-count equality to the selected video duration.
- `[VideoEncoder] Final packet timeline` and `[VideoEncoder] Final metadata durations`: mux-level final duration evidence.
- `[VideoEncoder] Post-mux duration probe ...`: post-write reopened-file duration check; this is the pass/fail authority for external decoded stream duration. It names the end a decoder reaches and the end the container states; how padding is counted per container: `cfr-capture-sync.md`.
- `[VideoEncoder] Post-mux audio duration rounding evidence ...`: reopened MKV duration delta is at or below one audio sample / one mux timebase tick. Treat this as informational rounding evidence; larger post-mux deltas still warn.
- `dx12_av_sync_test.exe` logs `AVSYNC AUDIO_BUFFER` once per second with sample cursor, padding, available frames, underrun count, and stimulus time. `AVSYNC START audio ... audioStartQpc=... stimulusStartQpc=...` anchors the app-rendered sine schedule against the video event schedule.
- `tools/analysis/analyze_av_sync_stimulus.py` decodes every audio stream to mono float, detects the scheduled sine-frequency transitions with a coarse state machine plus short-window Goertzel refinement, compares strict streams against recovered video event transitions, and checks inter-track spread across strict tracks. Use `--non-strict-audio-ordinals` for mixed and microphone streams so they stay visible without creating false failures.
- `tools/analysis/run_av_sync_matrix.py` keeps Track 1 system loopback and Track 2 app loopback strict by default. Track 3 mixed and Track 4 microphone stay opportunistic unless a run explicitly demands them. If unrelated desktop audio is playing, pass `--external-system-audio` so system loopback is evidence rather than a deterministic gate; otherwise keep it strict.

## Validation

Focused regression coverage lives in:

- The 2026-07-18 latency-diagnostic/stop-lifecycle follow-up passed the combined 89-test `ProcessIPCTest.*:AudioCaptureSourceTest.*:ConfigTest.*` gate, incremental product build `0.1.5085`, and the exact 1,728-test/132-suite native gate plus all five Python tool self-tests.

- `tests/test_config.cpp`
  - Inheritance and override behavior for `downmix`, `bitrate`, `sample_rate`, and `bit_depth`.
- `tests/test_audio_encoder.cpp`
  - PCM alias/alignment/bit-depth variants, Opus/libopus policy, native AAC NMR speed-zero verification, multichannel bitrate/layout behavior, codec boundary lengths, explicit priming/discard accounting, FLAC EOF control-packet classification, pure silence, and repeated fresh-resource cycles for AAC/ALAC/FLAC/Opus/PCM.
- `tests/test_audio_mux_integration.cpp`
  - Production Matroska mux path writes AAC, ALAC, FLAC, Opus, and PCM from one deterministic PCM source, reopens with the bundled FFmpeg libraries, fully decodes every stream, and requires identical decoded endpoints plus codec-relative correlation within 1 ms.
- `tests/test_process_loopback_protocol.cpp`
  - Ordered lifecycle/data round trips, independent diagnostic ring, wrap, full-ring behavior without consumer-cursor theft, oversized packet rejection, bounded worker restart, and resource-reclamation policy.
- `tests/test_process_tree_selection.cpp`
  - Multi-process name resolution selects the same-name tree root rather than the first enumerated child, chooses the largest independent tree deterministically, contains missing-parent/cycle inputs, and recycles only for a newer render-session PID inside the selected tree when activation is unqualified or lacked target-session evidence.
- `tests/test_audio_resampler.cpp`
  - Channel-mask preservation for stereo and 5.1 resampling paths.
- `tests/test_audio_sync_utils.cpp`
  - Packed/interleaved silence buffer sizing includes every channel, final packet durations clamp to the video sample target, timeline-valid startup no longer waits for buffered real audio, app audio stays optional until first packet, pre-start app-audio packets make the app source strict for bootstrap, source write cursors never trail the encoded track cursor, late first packets overlap already-encoded silence, and `ClampTimelineGapSamplesToCapacity` bounds an oversized/out-of-domain leading-silence gap to the ring capacity while leaving in-range gaps and degenerate inputs untouched.
  - Started, timeline-valid sources classify packetless/large-shortfall ranges as route-local expected silence, while partial ordinary pulls still defer briefly for real samples. Source-level coverage requires that this classification reaches the mixer and forbids the removed destructive backlog-resync call/log.
  - `ShouldSuppressBufferDeferForCatchup` multi-app track-freeze fix: suppresses the buffer-wait defer only when the track is >2s behind the live target (forces catch-up progress so a co-mixed live source can't freeze the track), and never during legitimate startup catch-up.
  - Process-loopback epoch coverage distinguishes initial activation, ordinary packets, endpoint audio, and real app-stream transitions; the composed restart case proves a long absence takes the late-live-join path instead of becoming a ring-sized timeline gap.
  - `MultiAppCatchupDoesNotFreezeOnUnderBufferedLiveSource` composes the two production decisions exactly as `PullAndEncodeAudio` (`!ShouldSuppressBufferDeferForCatchup && ShouldDeferCfrAudioPullForSourceBuffer`) with the real freeze values (warp 0.5s chunk, co-mixed live source ~100ms, track 100s behind): asserts the pre-fix path WOULD freeze and the fix catches up instead — the deterministic regression guard for the freeze.
- `tests/test_audio_time_utils.cpp`
  - Loopback capture-latency compensation clamps safely and leaves non-loopback timestamps unchanged, and `SanitizeCaptureQpcPosition` passes through healthy positions but replaces far-future (the 192 kHz-loopback ~497-day garbage) and far-past/zero positions with the live QPC, trusting the value only when no reference clock is available.
- `tests/test_audio_recovery_policy.cpp`
  - Stream-recovery policy (`audio_recovery_policy.h`): event-mode first-packet fallback fires only for an unqualified event activation at its deadline and never for polling/qualified streams; `IsFatalWasapiStreamError` flags only the device-invalidation family (not transient AUDCLNT errors, `S_OK`/`S_FALSE`, or generic `E_FAIL`); `NextRecoveryBackoffMs` doubles from base to the cap; `RecoveryBackoffElapsed` allows the first attempt immediately and otherwise honors the window and a backwards clock; `ShouldReactivateForSilentStall` never fires before the current activation's first packet, requires the full silent window, cannot repeatedly churn a silent replacement, still honors backoff between attempts, and ignores a backwards packet clock. Source-level wiring coverage verifies the capture loop uses current-activation qualification rather than session-lifetime packet history.
- `tools/analysis/analyze_capture_av.py`
  - Strict post-write validation with FFprobe/FFmpeg: full video/audio scan, decode stderr checks, waveform-tail marker spread, `--strict-sync-events`, and log-event gates for forced bootstrap, bootstrap trim, live source underrun, audio trim/drop/live-or-unclassified extreme drift, the read-stall freeze precursor (`audio_large_cfr_backlog`) and removed destructive-resync signature (`audio_catastrophic_resync`) — both strict-zero — WGC fresh catch-up, stop-drain abort, held stop repeats, nonzero drain duplicate summaries, writer finalize/probe faults, genuine late app-source backlog without live join, CE crash output, and multi-source stop-time shortfalls. Source-qualified stop-force-drain backlog and stop-tail padding stay visible as diagnostic context because endpoint clamping excludes them; live equivalents remain strict.
- `testapp/av_sync_stimulus.h` and `tests/test_av_sync_stimulus.cpp`
  - Shared deterministic event schedule, frame-marker, palette, smooth-lane, and zero-crossing audio boundary coverage used by both the app and analyzer expectations.
- `tools/analysis/run_av_sync_matrix.py`
  - Runtime matrix for WGC/inject, AAC/ALAC/FLAC/Opus/PCM, and 60/120 fps cases. It rewrites/restores `installed/captureengine/config.ini` per run, records system/app/mixed/mic tracks, snapshots CE logs into each scenario folder, and stores analyzer plus triage reports per scenario.
  - The repository root is two levels above `tools/analysis`, independent of cwd. A CLI dry-run fixture copies the runner into that layout with installed assets and launches it from an unrelated directory; it catches the relayout regression that searched under `tools/installed`. `build_triage_command` forwards `--ffmpeg`/`--ffprobe` to the per-scenario `analyze_capture_av.py` triage (it fell back to a bare `ffprobe` on PATH and failed after a passing capture); the matrix self-test asserts the forwarding. Verified 2026-10-09.
  - `analyze_capture_av --self-test` executes six groups. Five split fixture files previously started with `if False`, so their 393 assertions were not executed. They now define callable groups dispatched within the shared temporary-session scope. `test_capture_av_self_test_dispatch` replaces each group with a failure sentinel and proves the CLI self-test reaches it; it is registered in the Python tool gate. Verified 2026-10-09.
  - Completed-file track correlation requires two consistent high-confidence windows. `select_signature_correlation_windows` caps the normal 20-second window at half the retained signature when two existing minimum-evidence windows fit (normally at least five seconds each). A known 40 ms offset in a 16-second signature fails before this fix and is detected afterward; an aligned control stays clear. Shorter clips and weak shared content cannot establish absence of content drift. Verified 2026-10-09.
  - Stimulus audio leads are measured, not assumed: with `--app-audio-lead-ms auto` the matrix first runs a short lead-0 shot per capture method (`calibrate_stimulus_audio_leads`), uses the mean strict-track offset as that method's lead (keeping the below-target extra frames), writes it to `matrix_report.json` and compares it with `installed/captureengine/avsync_runs/stimulus_lead_baseline.json` (warning above 15 ms). The fixed constants (WGC 76, inject 45/50) remain only as the `--lead-calibration off` fallback. `--audio-latency-autodetect` enables the product probe in the scenario config. Verified 2026-10-09: WGC/inject x ALAC/AAC quick gate passes.
  - Opus final packet (fixed 2026-10-09): libopus (960-sample frames, 312 lookahead) drains one packet more than the padded input needs when the target end sits in the first 648 samples of its last input frame (`target % 960` in 1..648, about two thirds of recordings). That packet starts at or after the target; with the encoder's own end skip (`frame - duration`, 648) plus the recorder's 800 the signalled discard (1448) exceeded the 960-sample packet, so decoders ignored it and the track ran 1448 samples long. `AudioEncoder::Flush` now drops packets whose pts is at or after the target and adds only `pts + frame - target - existingEndSkip` to the last kept packet (AAC is unaffected: its extra packet always contains the end). The post-mux probe counts only the skip beyond what a short tail packet's duration already excludes (`ComputeResidualTerminalDiscardSamples`). Tests: `AudioEncoderFinalPacketTest.LastPacketTimelineLandsOnTheTargetAtEveryPositionInTheLastFrame`, `CodecsDecodeToTheExactEndpointForEndsAtEveryPositionInTheFinalFrame` (Matroska + MP4), `ResidualTerminalDiscardCountsOnlyTheSkipBeyondTheShortTailPacket`. The old mux test only ever used `target % 960 == 0`. The project-pinned `external/ffmpeg/bin/ffmpeg.exe` does not start standalone (0xC0000135); decode checks used the unit-test binary's bundled libraries and, for recordings, the ffmpeg that the discovery manifest resolves (see `debug-tools.md`; the security-audit 8.1.2 build at the time). Open: inject raw A/V offset varies 28-52 ms between recordings of the uncapped stimulus (queue/screen-time dependent), so the self-calibrated mean-offset limit (+/-15 ms) can flake on inject by a few ms; rerun before treating a marginal inject offset as a regression.

Verified on 2026-06-04:

- Earlier in the same codec/layout hardening pass, a one-time FFmpeg refresh was completed after enabling `libopus` and concrete PCM encoders. Normal validation can now use `--skip-updates` unless the FFmpeg codec set changes again.
- `python build.py --skip-updates --run-tests --gtest-filter=AudioSyncUtilsTest.*:AudioEncoderTest.OpusUsesLibopusAtFortyEightKhzAndScalesMultichannelBitrate:AudioEncoderTest.OpusFlushPadsPackedSilenceWithoutPacketsPastTarget` (59/59 focused tests passed; build 0.1.3740)
- `python build.py --no-build --run-tests --skip-updates` (898/898 tests passed; build metadata 0.1.3741)
- `python build.py --skip-updates` (build 0.1.3742)
- Validator control checks against the supplied pre-fix recordings: ALAC `H:\captures\capture_6077109.mkv` passed strict spread/video-delta/decode/tail/log gates; old PCM `capture_6396843.mkv` failed on forced bootstrap, bootstrap trim, and a one-sample tail-marker spread; old Opus `capture_6344312.mkv` failed on forced bootstrap, bootstrap trim, and nonempty Opus parser stderr. Those old files are evidence that the checker catches the prior failures, not proof that fresh post-fix runtime captures are clean.

Updated on 2026-06-05:

- CFR audio recovery was hardened after fresh WGC captures showed pitch/distortion/desync despite equal packet durations. WGC/inject video pressure is handled on the visual side; audio trims/drops are no longer used as CFR recovery, and source-clock compensation is capped to `0.05%` only on settled, healthy timelines.
- `tools/analysis/analyze_capture_av.py --strict-sync-events` now applies zero thresholds to known audio trim/drop/underrun events and WGC stale-catchup/stop/post-stop events.
- Verification passed: focused build/test 137/137 for `CapturePipelinePolicyTest.*:AudioSyncUtilsTest.*:AudioResamplerTest.*`, required `python build.py --skip-updates` on build `0.1.3756`, and required `python build.py --no-build --run-tests --skip-updates` with 905/905 tests at displayed metadata `0.1.3757`.
- WGC exact-stop validation was tightened after `installed/captureengine/logs/20260605_163937` showed equal stream durations but a frozen visual tail with continuing audio. `--strict-sync-events` now also fails `audio_extreme_drift`, WGC held stop repeats, and nonzero WGC drain duplicate summaries. Focused WGC policy tests passed on build `0.1.3761`; required `python build.py --skip-updates` passed on final build `0.1.3764`; required `python build.py --no-build --run-tests --skip-updates` passed 905/905 with displayed metadata `0.1.3765`.

Updated on 2026-06-11:

- Deterministic multi-track stimulus validation now covers strict pure system/app loopback plus opportunistic mixed/microphone evidence. The analyzer Python syntax check, `--self-test`, and matrix dry-run passed; focused stimulus tests passed on build `0.1.3869`; required `python build.py --skip-updates` passed on build `0.1.3870`; required no-build full unit tests passed 946/946 with displayed metadata `0.1.3871`.
- Live ALAC 60 fps smokes passed for WGC and inject. WGC `installed/captureengine/avsync_runs/20260611_173528/wgc_alac_60fps` reported strict system/app offsets around 70/74 ms and spread around 4 ms; inject `installed/captureengine/avsync_runs/20260611_173609/inject_alac_60fps` reported strict system/app offsets around 30/56 ms and spread around 27 ms. Both had corrupt markers at zero and exact CE audio durations. Mixed/microphone streams remained non-strict diagnostic evidence.

Updated on 2026-06-12:

- Full strict system/app matrix `installed/captureengine/avsync_runs/20260612_200944` passed WGC and inject across AAC, ALAC, FLAC, Opus, PCM and 60/120 fps with planned source-stall evidence. Worst strict values were max A/V event offset `20.285 ms`, max absolute mean offset `12.907 ms`, and max inter-track spread `5.99 ms`.
- The matrix exposed a real inject app-audio startup race in an Opus 60 run (`Track 2 fullSilence=800`, about 16.7 ms). The fix makes app-audio with pre-start process-loopback packets non-optional for bootstrap until post-start real samples are buffered. Focused regression tests passed in `AudioSyncUtilsTest.OptionalUnstartedAppAudioDoesNotBlockStartupPriming` and `AudioSyncUtilsTest.AppAudioRemainsOptionalUntilTimelineValid`.
- Additional runtime checks passed for WGC 45 fps source into 60 fps CFR (`20260612_202629`), GPU-load Opus/PCM at 60 fps (`20260612_202716`), and 1080p/120 PCM WGC+inject (`20260612_203000`). Microphone evidence remains opportunistic; if the system mic is disabled, system/app tracks still provide deterministic coverage.
- `installed/captureengine/logs/fortiappaudiodied` proved duplicate/mixed app-source routing must handle sparse sources after bootstrap. Tracks 1 and 2 were multi-source app tracks and stopped about `231883 ms` short while the system track reached the target; the fix silence-pads sparse started app sources and loops final force drain instead of blocking the whole track. The accompanying crash was a writer finalization ownership bug: after a 5 s async writer timeout, the old code detached and synchronously wrote the trailer on the same FFmpeg context. The current policy logs `writer_finalize_timeout` and leaves the async writer as the sole owner.

Updated on 2026-06-14:

- `installed/captureengine/logs/fortiaacdelayhangingprocess` showed a codec-independent app-audio content delay: Brave process-loopback sources joined about `7.46 s` late, retained source-local backlog, and then produced gap-silence/underrun evidence even though final stream lengths were exact. The fix makes a first-active late app source join at the current track cursor, trim stale first-packet backlog, and log `Late app source live join` plus `qjoin/qjoinKeep`.
- `installed/captureengine/logs/fortisubsequentcapturedied` and the dump from `fortiaacdelayhangingprocess` showed media shutdown stuck in the post-mux probe path. Mux finalization now closes the trailer/file before optional post-mux validation starts, logs `mux_closed` / `post_mux_probe_start`, and bounds/cancels the probe so destructor shutdown cannot wait forever.
- Late-app runtime validation passed at `installed/captureengine/avsync_runs/late_app_fix_20260614_0344`: WGC+ALAC and inject+AAC both live-joined the delayed source, ended all tracks sample-exactly, completed post-mux probes immediately, and produced no dumps or lingering CE/test processes. At that time `AppAudioCapture` abandoned process-loopback COM interfaces; the later disposable-worker process boundary supersedes that historical in-process workaround and is now hosted by the CaptureEngine image. Triage still treats any crash log as `ce_process_crash`.

## Open Questions / Stale-Risk

- This hardening pass intentionally did not run `tools/analysis/run_av_sync_matrix.py`, stimulus captures, or automated real-time soaks. Real WGC/DXGI/inject, VRR/stall/overload, long-runtime, application churn, and endpoint recovery evidence remains a manual validation handoff. Use the completed-file analyzer on those recordings/session logs; synthetic matrices remain a separate future release gate only when explicitly authorized.
- Synthetic tests cover the codec/config/layout policy, but they do not prove every real device's channel mask maps losslessly. Logs should call out unknown masks so those devices can be handled explicitly.
- Process-loopback teardown: the February/June crashes have no surviving dumps and remain unattributed. The M24 probe (2026-10-21) exercised 2700 historical teardown orders and 450 product cycles without a crash, but its main-thread COM initialization masked the missing MTA owner. The 2026-10-27 analysis above establishes the later worker crash root cause and supersedes that probe as evidence of teardown safety. Retiring the disposable worker for in-process capture still requires broader hardware validation.

## Endpoint following and device-less start (2026-09-24)

- `AudioCapture` registers an `IMMNotificationClient` (`audio_capture_endpoints.cpp`) on its worker's enumerator.
  Callbacks only set flags; the worker (`serviceEndpointNotifications` in `audio_capture_loop.cpp`) acts on them.
- **Default switch**: a source with no configured device follows `OnDefaultDeviceChanged` for its own flow and the
  console role (`IsFollowedDefaultDeviceChange`), and re-activates immediately (backoff reset) when the default is
  a different endpoint (`ShouldSwitchToNewDefaultEndpoint`). Before, only `AUDCLNT_E_DEVICE_INVALIDATED` moved a
  stream, so a default switch with the old device still present recorded silence.
- **No device at start** (missing, busy, privacy-denied): the worker now starts without a client and the existing
  recovery loop acquires the endpoint later; device arrival (`OnDeviceAdded` / state ACTIVE) resets the backoff.
  Spans without a client count as `deviceUnavailableEpisodes_` and make the completion degraded.
- The recording-start reset of the cursor containers (`ResetAudioPullStateForRecording`) and the pull-side resize now
  hold `g_audioCursorSyncMutex`; the audio worker keeps running across that reset. Stop-path cursor reads were
  reviewed and are serialized by `muxMutex` / thread joins. Open: the worker's `cachedTrackToSources` iteration in
  the stop catch-up path is not under the leaf lock.
