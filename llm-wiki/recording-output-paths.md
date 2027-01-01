# Recording Output Paths

Last cross-checked: 2026-12-30 (slow and lost destinations; unit tests run, hardware pending); 2026-12-26 (what recovery may delete); 2026-12-20 (fragment length; 2026-12-19 MP4/MOV file types and the recovery of a torn fragment; before: 2026-12-13, staging reservation deferred to `OpenOutputAndWriteHeader()`, explicit inject fast-fail `NoInjectTarget`; unit tests run)

## Summary

All capture outputs use `ce::capture_output::ReservedCaptureOutput`:

- Normal video recordings defer staging reservation until the first video frame opens the muxer (`VideoEncoder::OpenOutputAndWriteHeader()`) and write through `VideoEncoder` to an unpublished same-directory file with the final container extension (`.mkv`, `.mp4`, etc.); idle media initialization and pre-live cancellations create no output or in-flight journal entry. The file receives its final collision-safe name after valid mux finalization. When recording through an active `[Profile.<name>]`, the published name replaces the default `capture` prefix with the sanitized profile name (spaces preserved; invalid filesystem characters substituted; audio-only appends `_audio`).
- Audio-only recordings reserve through `MediaEngine::InitAudioOnlyMuxer()` in `mediaengine/mediaengine_impl.cpp`.
- SDR PNG and HDR AVIF screenshots reserve and atomically publish through `captureengine/media/screenshot_encoding.cpp`.

`[Output] output_dir` may be empty, relative, absolute local, UNC, or a mapped-drive path. `[Output] screenshot_dir` follows the same rules. Empty video, audio-only, and screenshot output writes to the `captures` subfolder next to the executable. Relative output is resolved below the executable directory. All three paths preserve the mapped-drive behavior below. Legacy `[Video] output_dir` and `[Screenshot] screenshot_dir` remain readable.

## Reservation And Publication Invariants

- Filenames contain UTC milliseconds, the writer PID, and an atomic process-local sequence. A collision adds a bounded retry suffix.
- Window-only profile naming is resolved from the newly loaded profile vector in `refreshActiveConfig`, before
  `MediaEngineConfigEquals` and `MediaEngine_ReloadConfig`. The selected `WhitelistEntry` is owned across the refresh;
  a pointer into the previous `AppConfig::applicationProfiles` must never survive its replacement.
  `profile_window_policy.h::ApplyRecordingOutputProfile` fills both profile-name fields only when no process profile
  matched and the selected screen-capture route still exists. Focused coverage is in `test_process_selector.cpp`;
  the 2026-11-06 follow-up was source-reviewed but its tests/build were explicitly left for the user to run.
- `ApplicationProfile::section` remains an active-code-page lookup name, as returned by `ConfigSource::SectionNames`.
  `ApplicationProfileNameFromSection` converts its suffix to UTF-8; both `AppConfig::activeProfile` and
  `VideoConfig::activeProfile` carry that UTF-8 name into `RecordingOutputPrefix`. Never decode the section bytes
  directly as UTF-8 on a non-UTF-8 Windows locale. Injected 1252/932 code-page regressions and a representable-label
  loader regression are in `test_process_selector.cpp`. Section labels outside the loader's active code page remain
  subject to its existing lookup limitations; this fix does not change section enumeration or matching.
- The destination is reserved with `CreateFileW(CREATE_NEW)`. Existing paths are never truncated, removed, or selected as the recording destination.
- The reservation records the Windows volume/file identity. Failure cleanup deletes only a path that still has the reserved identity.
- A video muxer opens only an identity-owned same-directory reservation with the container extension. The container format is selected from configured metadata rather than the staging filename. Publication requires positive encoded duration and at least one successfully written video packet; a collision-safe atomic rename then exposes the final collision-safe name. A trailer or close failure with committed video no longer deletes the file (`VideoOutputDisposition::kPublishAfterFinalizeFailure`, 2026-09-23): `av_write_trailer` returns the AVIOContext's sticky error, so one transient write error anywhere in a long recording, or a full disk while the final cues are written, used to delete the whole recording. It is published with an `ERROR` log line; audio-only recordings follow the same rule (`ShouldPublishAudioOnlyOutput`). Warm-up cancellation and output without video still delete only the owned staging identity.
- An audio-only muxer writes a `capture_stage_*.mka` reservation (M22, below) and publishes it like a video. Successful close/trailer publishes the file; after a trailer or close error, at least one successfully written packet is enough to publish the recording with an error log. A failed empty output is still cleaned up by identity.
- **The reservation handle owns publication (2026-12-12).** It is opened `GENERIC_READ | DELETE` with share mode `FILE_SHARE_READ | FILE_SHARE_WRITE` (no delete sharing). Nobody else can delete, replace or rename the file, and any open that does not share delete fails with `ERROR_SHARING_VIOLATION` - so no reader (Explorer, a thumbnailer, a scanner, the Library) can hold the file in a way that blocks the final rename. `PublishToNewPath*` renames through that handle (`SetFileInformationByHandle(FileRenameInfo, ReplaceIfExists=FALSE)`, collision retry on `ERROR_ALREADY_EXISTS`/`ERROR_FILE_EXISTS`); `CleanupOwnedFile` deletes through it (`FileDispositionInfo`). A failed publication keeps the handle, and the caller decides with `Publish()` (keep the staging name) or `KeepStagingForRecovery()`. **Every writer of a reserved file must open it with `ReservedCaptureOutput::kWriterShareMode`** (read|write|delete): the output sink's target opens, the screenshot flush, and FFmpeg's file protocol (`tools/patches/ffmpeg/0008-win32-file-open-share-delete.patch`, which all FFmpeg file opens use - audio-only, replay remux, recovery remux, HDR AVIF). WIC's `InitializeFromFilename` does not share delete, so the PNG encoder writes into an HGLOBAL stream and stores the bytes through one such handle. `std::ofstream`/`_wfopen` do not share delete either: tests write reserved files through `CreateFileW` with the writer share mode.
- Root cause that led here: `MoveFileExW` reopens the file for DELETE access, and a reader without `FILE_SHARE_DELETE` - the Web UI's thumbnail of the staging file in session `20261212_100830`, FFmpeg's `_wsopen` sharing only read|write - made it fail with error 32 (`output_renamed_to_staging error=32`), leaving a finished recording under its `capture_stage_` name. Evidence: the thumbnail cache key for the staging file ID carried the pre-trailer size at 10:09:01.300, overlapping the rename at 10:09:01.283.
- A screenshot is fully encoded, flushed, and closed in a separately reserved `.part` file. Only then does the reservation's handle rename that same file to a fresh final-extension name. No zero-byte `.png`/`.avif` placeholder is exposed during encoding, no existing file is replaced, and a destination collision is retried with a bounded suffix.
- Video post-mux duration probing runs only after final atomic publication and uses the published filename. User-visible screenshot notification likewise occurs only after final atomic publication.

## Interrupted recordings (M22, 2026-10-21)

- **Staging everywhere:** video and (since M22) audio-only recordings are written as `capture_stage_<utc>_p<pid>_s<seq>`
  and renamed at publication (`capture_*` / `capture_audio_*`). An unfinished file is therefore always recognizable.
- **In-flight journal** (`common/capture/inflight_journal.h`): a staging reservation is recorded in
  `%LOCALAPPDATA%\CaptureEngine\inflight\<fnv64>.path` (unit tests: `CaptureEngine_UT`) via
  `ReservedCaptureOutput::TrackInFlight`, and forgotten on publish, staging-name publish, commit and owned cleanup.
  A failed cleanup keeps its entry on purpose. Independent of `log_level`, package ACLs and later `output_dir` edits.
- **What a crash loses:** FFmpeg's open Matroska cluster (now at most `kCrashSafeClusterMs` = 1000 ms,
  `mediaengine/mux/crash_safe_muxing.h`), up to 32 KiB AVIO buffer, CE's async packet queue and FFmpeg's interleave
  buffer. MP4/MOV lose the fragment that is open (a quarter of a second, plus what waits in the queue), or everything with `mp4_mode=regular`; see
  "MP4/MOV file types".
- **Recovery** (`mediaengine/mux/recording_recovery.h`, export `MediaEngine_RecoverRecording`): exclusive open fails
  while the writer's reservation handle lives (`kWriterAlive`); an unreachable parent directory (offline network share
  or disconnected external drive) returns `kFailed` (non-terminal) so the journal entry and any local `.spool` file stay
  until the share returns;
  if a local write-ahead `.spool` file exists for `staging`, `ReplaySpoolForStaging` applies its records first (and
  renames directly to `capture_recovered_*` in O(1) when the spool was already finalized with aligned tracks, index and
  duration); otherwise a stream copy to `capture_recovered_*` with index and duration, every track cut to one end:
  video keeps its decode-order prefix of frames ending by the earliest track end, audio is cut to that video end
  exactly (PCM by bytes, other codecs by `AV_PKT_DATA_SKIP_SAMPLES` -> Matroska DiscardPadding or the MP4 edit list).
  Cancellable (interrupt callback); a canceled or failed file stays for the next pass.
- **What recovery may delete (2026-12-26):** an empty file, one that holds a container header and nothing else, and an
  original whose whole content is in the repaired file. `av_read_frame()` reports a failed read, damage and the end of
  the data alike, so `StagingReader` (`mux/staging_reader.h`) does the file access itself and tells them apart. A failed
  read ends the pass as `kFailed`; before that it published the part in front of it and deleted the original. Both passes
  must find the same packets per track, and the repaired file is flushed to the disk before the original goes. Damage in
  the middle, packets without a usable common end and a file over 1 MiB without a readable packet keep the original as
  `capture_incomplete_*`.
- **A damaged spool** gives back the records in front of the damage; the spool stays, because what follows the damage
  exists nowhere else. A spool or size that cannot be read at the moment is `kFailed`, not corruption. Whether there is a
  spool is only known from opening it: "not found" means none, every other error means unknown and `kFailed`. There is no
  separate existence check any more, because its error read as "none" and the spool was deleted.
- **Runtime:** `ce::role::RecoverInterruptedRecordings` walks the journal (loads mediaengine scoped, only with entries);
  the engine runs it on a worker after READY, after a failed recording, and after any degraded/failed finalization
  (`engine_recovery.cpp`, `Engine::ReportFinalizations`), publishes `CE_EVENT_RECORDING_RECOVERED`, cancels at
  shutdown. The app shows a tray balloon.
- The repair reads the file twice and writes it once, so a long recording on a share takes many minutes.
- Logs: `[RecordingRecovery] staging=... bytes=... repair started`, `repairing, pass N of 2: P% of ...` every 30 s
  (`mux/repair_progress.h`) and `staging=... outcome=... end_ms=... longest_tail_ms=...` per file (mediaengine, through
  the log callback the caller passes: the client's process has no process-wide sink and lost them until 2027-01-01), a
  `journal entries=... recovered=...` summary and `pass started/canceled` lines (runtime).
- Tests: `RecordingRecoveryTest` (crashed MKV with AV1+AAC+FLAC+PCM, MKA with Opus/PCM/AAC, fragmented MP4: equal
  track ends to the sample, index, duration; empty, unreadable, live writer, missing, canceled),
  `RecordingRecoveryFailureTest` (failed reads in either pass, damaged and unreadable spools), `InFlightJournalTest`,
  `RecordingRecoveryRoleTest`, `EngineRecoveryTest`.

## MP4/MOV file types (`[Output] mp4_mode`, 2026-12-19)

- `hybrid` (default): FFmpeg `+hybrid_fragmented+frag_keyframe+delay_moov`, `frag_duration` 0.25 s. While it runs the file is
  `ftyp free free moov moof mdat ...`. At stop the muxer appends the full moov, then patches the size of the second `free`
  so that it becomes one `mdat` over all fragments: `ftyp free mdat moov`. Media data is never rewritten, and the patch is
  the last write, so a stop interrupted between any two writes is still readable. Not combinable with `faststart`.
- `regular`: moov only at the end. `fragmented`: stays in fragments, brand `iso5`, no length in Explorer, no full index, and
  the edit list is written up front, so its audio can end up to one audio frame late.
- Why hybrid is safe as the default: from identical packets, a finished hybrid file reads the same as a regular one (boxes,
  brand, lengths, frame counts, every timestamp, decoded audio) for H.264/HEVC with B-frames, uneven frame times, AV1, and
  AAC/ALAC/FLAC/Opus/PCM in MP4 and AAC/ALAC/PCM in MOV. `default_base_moof` must stay out: it would make the brand `iso5`.
- `delay_moov` (kept for the priming edit list) means **no fragment is written before every track has a packet**; until then
  the recording sits in memory. CE's tracks generate silence from the start, so the first fragment comes as soon as
  the encoder delivers. `[VideoEncoder] crash-safe muxing: first fragment written after N ms` says so; `WARN: no fragment written` after
  10 s means a track has no packets.
- **Why a quarter of a second (2026-12-20):** FFmpeg writes a fragment in one go inside `av_interleaved_write_frame`. At
  125 Mbit/s the 1 s fragments were 15-25 MB, and a network drive blocked the writer 105 times in 29 min for 0.25-2 s
  (session 20261220_100517; MKV to the same drive, with 5 MiB clusters: 1-4 times). Nothing was lost: queue peak 49 of
  512 MB. A quarter is 4-6 MB there and costs a few KB/s of index. Effect on that drive not measured yet.
- **Do not use `frag_size`.** It can end a fragment on a packet whose own track has none in it yet; FFmpeg n9.1 then takes
  the packet after it for the track's end and moves the current one's decode time by a frame. The time and keyframe limits
  ask for an entry first, so they are exact (`AFinishedHybridFileReadsExactlyLikeARegularOne`, also with 20 ms fragments).
- Replay clips: hybrid means regular there. A clip is written in one go and no recovery looks for a partial one.
- `fragmented_mp4` is read and ignored. Every config.ini was created with `false`, so it is no choice of regular files.
- **FFmpeg refuses a whole file that ends inside a `moof`**, with every complete fragment in it. The recovery cuts that
  rest off first (`DropUnfinishedFragmentIndex`). A torn `mdat`, a torn final `moov` and a second `moov` read fine.
- The media engine's config comparison is `VideoConfig::operator==` (defaulted). The hand-kept list it replaced had missed
  the MP4 switch, so a changed value did not reach a warm engine.
- Tests: `Mp4ModeTest` (hybrid = regular, cut at every box, stop interrupted between any two writes, lost destination byte
  for byte, > 4 GiB), `VideoEncoderMp4ModeTest` (through the real writer), `AudioMuxIntegrationTest` (exact ends, both
  modes), `FirstFragmentWatchTest`.
- A real one: 29 min, AV1 + 2x AAC, 27 GB to a network drive, all tracks exact to the sample (session 20261220_100517).
- Not verified yet: editors (Premiere, Resolve, Vegas).

## Mapped Drives And Elevation

Windows UAC split tokens can make a mapped drive such as `Z:\Captures` unavailable to an elevated CE process even when the same user can access it from non-elevated Explorer. CE now handles this by rewriting drive-letter absolute mapped-drive paths to UNC before creating the output directory or opening the muxer file.

Resolution order:

1. `WNetGetConnectionW("Z:")` via dynamically loaded `mpr.dll` for a live mapping visible to the current token.
2. `HKCU\Network\Z\RemotePath` as a fallback for persistent mappings, which is the important elevated-process case when the live split-token mapping is not visible.

Only drive-absolute paths (`Z:\...` or `Z:/...`) are candidates. Existing UNC paths, local paths without a network mapping, and relative paths are unchanged. When a mapped output directory is rewritten, CE logs the original path, resolved UNC path, mapping source (`live_mapping` or `registry_mapping`), drive letter, and both lookup status codes.

Limits:

- A temporary/non-persistent mapping that is invisible to the elevated token and has no `HKCU\Network\<drive>\RemotePath` entry cannot be reconstructed; use a UNC path directly in that case.
- UNC access still depends on Windows credentials and share permissions. This fix removes the drive-letter visibility problem; it does not bypass network authentication.

## Source Anchors

- `common/platform/path_utils.{h,cpp}` (`ResolveMappedDrivePath`, `ReplaceDriveRootWithRemotePath`)
- `common/capture/reserved_capture_output.{h,cpp}` (`ResolveCaptureDirectory`, `ReservedCaptureOutput`)
- `mediaengine/video/video_encoder.cpp` (`ReserveOutputStagingFile`, content-gated muxer publication and cancellation cleanup)
- `mediaengine/mux/mux_invariants.h` (`SelectVideoOutputDisposition`)
- `mediaengine/mediaengine_impl*.cpp` (`InitAudioOnlyMuxer`, audio-only ownership and publication)
- `captureengine/media/screenshot_encoding.cpp` (reserved staging and atomic final commit)
- `tests/test_path_utils.cpp`, `tests/test_reserved_capture_output.cpp`, `tests/test_mux_invariants.cpp`, and `tests/test_recording_start_feedback.cpp`

## Validation

- `ReservedCaptureOutputTest` covers forced identical clock/PID/sequence values for video, audio-only, PNG, and AVIF extensions. It also proves staging-to-new-name publication exposes no final placeholder and retries a collision while preserving the byte-identical existing output.
- `MuxInvariantTest.VideoOutputPublishesOnlyFinalizedCommittedVideo` locks the independent cancellation, mux-finalization, duration, and written-video-packet publication gates.
- The current cancellation-safe video publication change passed focused lifecycle/mux/source-contract coverage, incremental installed product build `0.1.5128`, the complete exact-build native suite, and all six Python tool self-tests.

## Stalled local writes, local write-ahead spool, and media-initiated stops (2026-11-03)

- **Bounded I/O deadline & in-flight busy accounting:** `video_encoder_streaming.cpp` gives local output operations a
  bounded deadline (`kLocalOutputIoTimeoutMs`) and breaks a blocked writer with `CancelSynchronousIo`.
  `video_encoder_write.cpp` services that deadline both at `WriteFrame` entry and inside the full-queue backpressure
  loop before acquiring `queueMutex` (`VideoEncoderOutputTruthTest.FullQueueStillServicesExpiredOutputIoBeforeTakingTheQueueLock`).
  `ce::mux::MuxWriterActivityTracker` (`mediaengine/mux/mux_queue_pressure.h`) folds the elapsed time of a currently
  blocked write into each queue-pressure window without double-counting it on completion, preventing false `writer busy
  in writes 0.0%` diagnostics during multi-second kernel write stalls (`MuxQueuePressureTest`).
- **Slow and lost destinations:** next section.
- **Media-initiated stop notice (`common/capture/media_ended_recording.h`, ABI 75):** when the media helper ends a live
  recording on its own (`OutputFailed`, `VideoOutputFailed`, or `OutputSpoolExhausted`), it
  publishes `ce::media_end::RequestStop` (`CaptureState::mediaEndedRecording`, encoding the recording's live stamp and
  reason) alongside `cmdStopRecording`. `RecordingSession::Reconcile` (`runtime/recording/recording_session.cpp`)
  recognizes the stamp-matched notice and retires the media child into `finalizing_` instead of mistaking its normal
  post-save exit for a helper crash.

## Slow and lost destinations (`ce::mux::ResilientOutputSink`, 2026-12-30)

Sources: `mediaengine/mux/resilient_output_sink.{h,cpp}` (muxer side, destination thread), `output_spool.{h,cpp}` (file format,
recovery replay), `output_file_io.h`. Tests: `tests/test_output_sink_slow_target.cpp`, `test_resilient_output_sink.cpp`,
`test_recording_recovery.cpp`, `test_mp4_modes.cpp`.

**Why:** session `20261230_040042` r0002 (4K120 AV1, 125/200 Mbps, SMB share). For nine minutes the share took 12 MB/s on average
where the recording needs 14, with single writes blocked for up to 14.4 s. The muxer waited in the write, the 512 MB packet queue
filled, 46,141 of 154,958 frames became repeats and the video fell 20.5 s behind. GPU about 40%, encode under 2 ms: nothing
to gain in the encoder. The spool existed, but only for writes that *fail*, and none did. Why the share stalled is unknown.

- **A thread of its own writes to the destination** ("CE media output"). The muxer hands over `(offset, bytes)` and returns. Order is
  kept, so patches at the front (MP4 `moov`, MKV Cues) are ordinary writes.
- **Up to 64 MB wait in memory** (neighbouring writes joined up to 1 MB), so an ordinary pause never touches the disk. Beyond that
  everything not confirmed, including the write under way, goes into `%LOCALAPPDATA%\CaptureEngine\spool\<fnv64>.spool`. The
  destination's thread empties it while the recording goes on; once it has caught up the spool is deleted.
- **Settings** (`[Output] local_cache`, `local_cache_dir`; Web UI: Recording, "Files and screenshots"): `local_cache=false` gives a
  destination that is only *slow* no spool, so the muxer waits; a *lost* one still gets one, because the recording would end otherwise.
  A chosen folder has to be writable and on a drive of this PC (no UNC path, no network drive), else the usual folder is used and
  logged (`ChooseSpoolFolder`).
- **A spool in a chosen folder has a note** `spool\<fnv64>.place` in the usual folder with its path, written before the spool. Recovery
  follows it and needs no setting, which may have changed since. When the folder is not there (drive not connected), the spool counts as
  unreadable, not as absent, so the recording stays in the journal until the drive is back.
- **Limit:** free disk space minus 10 GB (`kSpoolKeepsFreeBytes`). Every 256 MB the destination is flushed and the front of the spool
  given back (sparse file), so it needs the backlog's size and not the recording's. No spool when it would be on the destination's own
  disk. Without room the muxer waits, the packet queue fills and the byte budget brakes (`cfr-capture-sync.md`).
- **Lost destination:** a write that fails, or takes over 30 s (`CancelSynchronousIo` from the muxer's side), closes the handle.
  Every 5 s it is opened again, cut to the spool's base and given the whole spool again: what it took through the old handle may
  be gone. Only then does a full disk end the recording (`SpoolExhausted`; at least 2 GB, plus 64 MB for the trailer).
- **Close** finalizes the spool first, so from there on recovery can finish the file whatever happens to the process, then waits as long as
  the destination makes progress (`onDrainProgress` feeds Stop's stall watch). Otherwise the spool is left to recording recovery
  (`KeepStagingForRecovery`). Only `Discard` deletes a pending one.
- **Invariant:** staging file cut to the spool's base + all records from its first one = the whole file so far, at every moment. A base only
  moves after the destination was flushed. Version 2 of the header names the first record; version 1 (up to 0.1.7887) is still read.
- Only the last record of an unfinalized spool may be incomplete; bad magic or offsets outside the signed range keep the spool.
- **Log:** `[OutputSpool] '...' is slower than the recording`, `has caught up` (MB, seconds, highest backlog), `Output target paused`
  (writes >= 250 ms, summed per minute), `is reachable again`, `did not take the whole recording`.
- **Pending:** a game recording to a share that really stalls. The stall itself is only tested with injected gates and a blocked pipe.

## Open Questions / Stale-risk

- Runtime validation with an actual elevated CE process writing to a persistent mapped network drive should confirm the log reports `source=registry_mapping` when the elevated token cannot see the live mapping.
- A real hotkey stop during both inject and WGC/DXGI warm-up should confirm that no final recording and no lingering staging file remain; deterministic lifecycle and output-disposition tests cover the race and cleanup policy offline.
- Filesystem atomicity and identity semantics still depend on the destination filesystem implementing the corresponding Windows operations; network-share runtime validation remains useful.

## Source changes after the output opened (2026-09-24)

`mediaengine/video/encode_geometry_policy.h` decides what a committed recording does when its capture source changes:

- **Colour** (HDR on/off, 10-bit input appearing/disappearing; since 2026-12-26 the recording goes on, before that it
  was ended there): `OutputColorContract` (`mediaengine/video/output_color_contract.h`) keeps the HDR state and bit depth
  the stream header states, committed with the locked size in `CommitOutputContract`. `ShouldEncodeHdrOutput` and
  `ShouldUse10BitOutput` answer from it while the output is open, and `AdoptSourceColor` only takes over what the source
  is now (log `Source colour changed`). `GetRgbColorTransform` then converts: HDR into an SDR file by the existing tone
  mapping, SDR into an HDR file by `kSrgbToHdr10`/`kLinearSdrToHdr10`, with white at the Windows SDR white of the
  display and nothing above it, as DWM shows SDR on an HDR desktop. That white is the last one read while the source was
  HDR (`UpdateSdrWhiteLevelForCaptureArea`), because an SDR display has none. Such frames stay RGB in the retained
  reservoir. Before the output is open a re-initialization picks the new contract; `Init` refuses an encoder with
  `initDone` or `fileOpened` and releases the previous unopened `fmtCtx`/`codecCtx`/`stream` (2026-10-19,
  `VideoEncoderReinitTest`). Tests: `OutputColorContractTest`, `ScreenGrabColorContractTest`,
  `HdrTonemapParityTest.SdrInAnHdrRecordingSitsAtTheWindowsSdrWhite`. No recording of a real HDR switch yet.
- **Size**: the geometry is locked at header acceptance (`lockedGeometryWidth/Height`). A resized source is drawn
  by `FitSourceToLockedGeometry` (`video_encoder_geometry.cpp`) into a CE texture of the locked size, aspect
  preserved, centred on black, linear sampling, same typed format - every downstream path (VP, direct RGB, HDR
  P010 shader, repeat caches, face camera) keeps seeing the original geometry. The cursor state is kept raw and
  re-mapped onto the fitted rectangle (`AdjustCursorForFit`) for fresh frames and CFR repeats.
- **Persistent encode failure** (captureengine side): `ObserveVideoOutputAttempt` (`recording_health.h`) ends the
  recording after 5 s and >= 8 attempts with neither a fresh frame nor a cached repeat emitted (deferrals excluded),
  latching the video-degraded health flag.

Audio: sources that ran without their endpoint (`AudioCapture::GetDeviceUnavailableEpisodes`) and tracks with
`contentHoleSamples > 0` also mark the output degraded (`AudioSourcesLostTheirDevice`, `AudioTracksHaveContentHoles`),
and so do consumer-overrun losses and a dead audio worker (`AudioContentWasLost`, audit 4). Since 2026-09-26 video
and audio loss stay separate: `MediaEngine_GetLastOutputDegradedFlags` returns `kRecordingHealthFlagVideoDegraded`
(0x10) and/or `kRecordingHealthFlagAudioDegraded` (0x40); an audio-only file's container failures count as audio.
`CompleteRecordingFinalization` folds them into the health flags, the manifest records
`recording_degraded=none|video|audio|audio_and_video`, and the completion notification names the track. MP4/MOV decoded-endpoint
coverage now exists next to Matroska in `tests/test_audio_mux_integration.cpp` (mp4: aac/alac/flac/opus; mov:
aac/alac/pcm) - exact at 2026-09-24.
Hardware validation of all of this is pending.

## Forced-SDR video (`color_space=bt709` on an HDR source)

`SelectVideoToneMapParams` (`common/graphics/hdr_tonemap_policy.h`) chooses white and peak by *what* is captured, never by
a frame's own brightness, which would pulse:

- **An HDR game's own picture** (inject capture, any HDR10 input, or a screen grab the game fills): BT.2408 white (203 nits)
  and `max(1000, hdr_nominal_peak_nits)`, whatever the Windows SDR slider says.
- **The desktop DWM composed:** white = peak = the slider's white, so the curve is the identity and #FFFFFF stays #FFFFFF.
  Until 2026-12-22 it got the HDR curve with the slider's white: desktop white became 191, 18% grey 109, and an HDR game
  at a 400-nit slider had its 203-nit white at 159 instead of 191.

A screen grab learns which of the two it shows from `captureengine/media/captured_hdr_game.*`: the hooked game presents
HDR, and its window is the topmost one filling the monitor (or is the captured window). Focus does not count, so a click on
another monitor changes nothing. It is looked at ten times a second and stamped on each frame when it is queued
(`QueuedFrame::showsHdrGame` -> `D3D11FrameSubmissionDesc::absoluteHdr`), because a replay buffer outlives games. SDR
frames of a mode switch are bridged for 2 s; a minimized game is the desktop at once. Log: `[Media] The captured picture is
...` and `[HDR->SDR] ... content=absolute-HDR|desktop-1:1`, both on change.

What a game presents is kept per process: `SharedMemoryLayout::PresentedColors()` (`presented_color_reports.h`, ABI 91,
2026-12-26) holds sixteen entries of PID, `PresentedColor`, the window it presents in and how large. `Undeclared` is a 10-bit swapchain
whose colour space CE could not see, `UndeclaredScRgb` an FP16 one that declared nothing. Before ABI 87 one field named the
one process that presents HDR (ABI 84): a second HDR game took it, left it empty when it ended, and the first game was SDR
from then on. Rules:
- A process reports only itself, with every Present. Of several swapchains the largest speaks
  (`hook/present/speaking_swapchain.h`), so a tool window does not decide. A smaller one takes over with its second Present
  in a row, told by the swapchain's own count (`GetLastPresentCount`): the capture and the overlay both report the same
  Present, and counting reports let a tool window win with its first one. `ReportPresentedColor` returns whether the
  swapchain speaks; captures and screenshots of the others are left out. A hook withdraws its entry when it goes dormant,
  the inject role that of an ended process (`RetireEndedProcesses`).
- An observer's colour, window and size are one 64-bit value (`PresentedSwapchain`, ABI 91), with a mark of the entry's owner
  in it. As separate fields a new window was read with the colour of the old one, and a late write of an ended process could
  land in the entry of the next.
- In the Vulkan layer only the speaking swapchain is recorded, photographed, handed over and reported
  (`LayerIPC_PresentShowsGame`, once per Present; `LayerIPC_ShowsGame` between Presents). While a Vulkan window is visible,
  a different window of equal or smaller size cannot take over by presenting faster. A replacement in the same window
  can still lower the resolution. DXGI shows one swapchain under several addresses, so the
  same size speaks at once. A destroyed or replaced swapchain ends its claim (`SpeakingSwapchain::Ended`). Its report is
  withdrawn in the same step, and reports go through `PublishIfSpeaking`, so a replacement's is never withdrawn with it.
- DXGI and the Vulkan layer watch the same process (DXVK, NVIDIA's DXGI transport), so an entry has one half for each
  (`PresentedColorObserver`) and `SettlePresentedColor` joins them: the Vulkan swapchain decides while there is one, since
  its colour space is never in doubt; DXGI only adds what it left undeclared. With one value the last of the two to
  present won, frame by frame. That holds for one window (ABI 90): in two they see two swapchains, the larger picture is
  the game's (`PictureOf`), and a frame takes nothing from the other observer (`FrameColor`). In one window two known sizes
  are two pictures only if their colours contradict as well (`CanBeSameSwapchain`): a translation such as DXVK scales a smaller
  back buffer to the window, which is one picture with two sizes. The captured window follows the same rule, with a child
  surface counted as the window itself.
- The Vulkan layer reports after a Present that succeeded (`ce::vulkan_present::Presented`, own result in `pResults`), and
  only takes its place back before it (`LayerIPC_ClaimPresentation`). DXGI defers a matching receiver or wrapper's
  observation to S_OK (`PresentColorScope`). Nested calls have separate results. An independent FG callback with
  no matching receiver still reports at observation time. Frame colour remains stamped at copy time.
- D3D12 keeps what is known of the game's swapchain for everything drawn elsewhere (overlay under FG, FSR screenshots) in
  `KnownPresentation` (`hook/present/known_presentation.h`), written only through `NotePresentation`. A 10-bit chain CE could
  not see inherits the state in the same window and clears it in another. Two of three writers used to store it as SDR.
- Readers take one snapshot of the source, its renderer, colour and window (`ReadSourcePresentation`), never single
  fields one after another: the source can change in between.
- Each inject frame carries what it is: colour (`SHARED_FRAME_CAPTURE_PRESENTED_HDR`, `..._UNDECLARED`,
  `..._UNDECLARED_SCRGB`) and `FrameGeometry` (size, format, adapter), all of the swapchain it was copied from. The layout's
  own width/format/LUID describe the textures on offer, not a frame. Copies that wait for CE's overlay or for the Present
  that shows them keep it with them (`hook/d3d12/dx12_frame_publication.h`, D3D11's `HeldFrame`, the Vulkan capture state):
  by the time they are published the next capture may have reported something else.
- Undeclared FP16 is HDR on an HDR display only (`PresentsHdrOn`), the one the reported window is on (`MonitorOfSource`,
  `captureengine/media/source_window.h`; the owner is checked, the process's main window is the fallback). A display Windows
  does not describe is `display_color::Mode::kUnknown`, not SDR: `SourceDisplay` keeps its last answer for the display and
  says HDR without one. `SourceDisplay` (`captureengine/media/source_display.h`) answers for one display, and every question
  asks anew which one the game's window is on; the session's loop keeps the answer fresh ten times a second. A frame without
  one looks itself on the inject thread: the first one decides about the whole file, and a recording can start before the
  game reported anything, so waiting for the loop's next look opened it as SDR.
- An undeclared 10-bit swapchain on an HDR display (`InjectColorsAreUnknown`): `capture_method=auto` records the composed
  picture instead of inject capture, explicit `inject` warns in the log and records it as SDR. When only the first frame
  shows it (the game had presented nothing at the start), the inject thread holds the frames back and the auto hand-over to
  WGC runs at once; if WGC cannot deliver, they are let through. `InjectHandover` (`captureengine/media/inject_handover.h`)
  is the one place that decides which of the two is recorded: the inject thread offers each frame, the loop claims the
  recording for the screen, and only one of them gets it. A frame of known colours ends the wait. Without a window at the
  start the loop looks for one while nothing is recorded (`armInjectFallback`, `followInjectHandover`).
- The screen capture that stands by is one of a certain game, window and display (`HandoverTarget`,
  `captureengine/media/handover_target.h`). That is checked before it starts and before it gets the recording; if one of
  them has changed it is prepared anew. Before, it could record the window of a game that was gone.
- Once the file is open it stays with inject capture, also when later frames are undeclared (one warning in the log): the
  encoder is bound to the game's device and codec context, and `ReleaseInjectDeviceStateForScreenGrab` works only before the
  first frame. Such frames count as what the frames of the same game before them were (`RecordedFrameColor`,
  `captureengine/media/recorded_frame_color.h`): a game does not leave HDR by making a new swapchain.
- A frame whose colours depend on the display names the one it was presented on (`FrameSlot::monitor`, stamped by
  `StampFrameColor`): the window can have moved before media looks. `SourceDisplay::IsHdr` asks about that one, and about the
  window's display now only without it or when it is gone.
- The file takes over size and colours of the first frame whose texture was opened (`VideoEncoder::EncodeFrame` opens the
  output after `WaitForFrameFence`).
- When the source ends, the hooked game in front takes the vacant place (`ClaimVacantSource`, from the hook thread's loop)
  and publishes its own textures again if another process had replaced them (`TransportReplacedByAnother`). The transport
  generation itself names the process that began it (ABI 88). `GetLuidSourcePid()` does not answer that: the metrics thread
  of every hooked game writes it several times a second, which hid the replacement, and media dropped every frame as stale.
- One game at a time writes (`MayProduceFrames`, `TakeProduction`; `session_source.h`): the source, or its split renderer.
  Every hook sees the recording request, and before ABI 89 all of them filled the one ring. The source has a session number,
  so a PID that Windows hands out again is not the old game. `ce::frame_ring::Publish` (`common/capture/frame_ring_publication.h`)
  is the only way into the ring for all APIs, textures of a game that is not followed are withheld until it is, and what an
  ended writer holds is taken from it by the inject role (`RetireEndedWriter`).
- Textures, fence, size, format, adapter and whether they are media's own go out together (`ce::producer::PublishTransport`,
  `common/capture/producer_turn.h`, 2026-12-26). A `Turn` holds the ring and the place, so a game that loses it in between
  finishes first. The Vulkan layer makes its textures with the swapchain, long before a recording, so it leaves a vacant
  place alone (`VacantPlace::kLeave`); only a frame to record takes it. Before, the handles were written without the
  ring, and a late one ended up under the next game's generation, where nothing tells it from that game's own. A frame
  whose (PID, generation) is not in place is refused (`kTransportReplaced`). A refused producer publishes with its
  next chance: D3D9/11 and OpenGL through `transportUnpublished`, D3D12 by not initializing, Vulkan through
  `SwapchainTransport::HandoverDue`, which gives each refusal a number of its own because it answers once per reason.
- The Vulkan layer keeps generation, size, format and adapter of a transport in the capture state of its device
  (`hook/vulkan_layer/layer_capture_transport.cpp`). One Vulkan process can have several devices; with one set for the process
  frames of one device went out with the textures and fence of the other. Another device of the same process replaces a
  transport just like another game does.
- Media's own textures (`EncoderTextures`, ABI 91) are asked for by one named producer (`Want`, `GiveUp`) and used by one
  transport generation (`Use`, `EndUse`). The generation publishes its fence alongside its handles even for encoder
  textures. A device preparing or retiring imports cannot redirect a pending frame to an older fence. A
  device that goes takes back its own request and use by compare-exchange. With two plain flags and a question before it
  ("are the textures in place mine?") it could take those of the game that had published in between.
- Each slot carries the session attachment from the producer's turn (ABI 92, former tail padding). A renderer stamps
  its client's attachment. Ingest rejects old attachments even if the same PID and textures return. Only after transport,
  geometry, handle and ownership checks may a frame change the colour inherited by later undeclared frames.
- A recording holds its game: `HoldSource` with exactly the attachment a frame was admitted for, before that frame decides
  about the file (a bit in the source word). If the place has changed since, the frame is dropped. A hook that attaches
  meanwhile does not become the source (`AttachSource`), or the recording would stand still. It takes the place when the
  recording has ended and its window is in front (`ServiceSessionSource`). The hold survives stopping inject during screen
  handover. Live detach or recording stop releases it, and the inject role does when media is gone. A replay buffer does not hold, since it runs for
  hours. Log: `[InjectLifecycle] A recording of another game is running`.
- The D3D11 capture follows its swapchain without a COM reference (`hook/capture/captured_source.h`): the retained one kept
  the game's old swapchain alive. Size, format or device changes rebuild the textures with the next Present.
Tests: `test_shared_hdr_source.cpp`, `test_dxgi_color_space_knowledge.cpp`, `test_frame_ring_publication.cpp`,
`test_captured_source.cpp`, `test_inject_source_lifecycle.cpp`, `test_captured_hdr_game.cpp`, `test_inject_handover.cpp`,
`test_vulkan_capture_transport_policy.cpp`. Not followed: which of several running games is in front while the source is still
alive. No hardware run yet.

Limits: an HDR game CE is not hooked into counts as the desktop, so its highlights above the slider's white are cut off. The
slider is read again once a second on a pool thread (`mediaengine/video/sdr_white_level.h`, 2026-12-26), for inject capture on
the display the game is on (`VideoFrameSubmissionDesc::captureLeft/Top`; it used to be the primary one). No hardware run yet.
