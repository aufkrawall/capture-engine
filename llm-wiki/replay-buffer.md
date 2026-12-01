# Replay Buffer

Last cross-checked: 2026-12-01 (initial implementation on `shadow-play-replay-buffer`; native compile/test gate pending worktree MSYS2 toolchain resolution).

Primary sources:
- `common/config/replay_buffer_config.h`, `common/config/config_load_misc.cpp`, `captureengine/config.ini.template`
- `common/capture/reserved_capture_output.cpp`
- `common/overlay/hotkey_matcher.cpp`, `runtime/desktop/global_hotkeys.cpp`
- `common/ipc/shared_defs_detail/{abi_constants_and_config,capture_state,abi_signature_and_helpers}.h`, `common/ipc/process_ipc.{h,cpp}`, `common/ipc/inject_control_channel.{h,cpp}`
- `mediaengine/mux/replay_buffer.{h,cpp}`, `mediaengine/mux/replay_buffer_{internal.h,snapshot.cpp,disk.cpp,disk_ring.cpp,remux.cpp,remux_plan.cpp,remux_audio.cpp}`
- `mediaengine/video/video_encoder_replay.{h,cpp}`, `mediaengine/video/video_encoder_{configure,encode,lifecycle,start}.cpp`
- `mediaengine/engine/mediaengine{,_init,_config,_recording_start,_recording_stop}.cpp`
- `captureengine/app/mediaengine_loader.{h,cpp}`, `captureengine/media/media_main_{start,start_loop,recording}.cpp`, `captureengine/injection/inject_main.cpp`
- `runtime/core/{engine,engine_lifecycle,recording_owner,event_queue,runtime}.cpp`, `runtime/api/runtime_commands.cpp`, `runtime/recording/recording_session.cpp`, `include/cengine/cengine.{h,hpp}`
- `frontend/tray/tray.{h,cpp}`, `frontend/app/frontend_main.cpp`
- `common/overlay/{recording_indicator_policy,pseudo_overlay_visibility,pseudo_overlay_completion}.h`, `hook/overlay/overlay_{adapter_render,adapter_render_frame,panel,panel_draw,panel_layouts,panel_strip}.cpp`, `runtime/desktop/pseudo_overlay_{internal.h,render.cpp,state.cpp}`
- Tests: `tests/test_replay_{buffer_config,buffer,buffer_mux,buffer_public_header,runtime,overlay_policy}.cpp`, `tests/test_{hotkey_matcher,global_hotkeys,output_completion_notification,process_ipc_late_reply,shared_runtime_state}.cpp`

## Architecture and invariants

- **Rolling GOP ring (`ce::mux::ReplayBuffer`):**
  - Captures already-encoded video + multi-track audio packets into GOP-aligned buckets (`IDR` video keyframes start a new GOP).
  - **RAM mode (`storage=ram`, default):** strictly zero filesystem writes during `Configure`, `PushPacket`, `SnapshotForSave`, `Reset`, or eviction. Disk I/O occurs exclusively inside `WriteSnapshotToFile` when saving a clip. Memory is bounded by `max_memory_mb` (`auto` = `min(25% total RAM, 50% available RAM)` clamped `[256, 4096]` MB); hitting the cap evicts oldest whole GOPs and sets `Stats::trimmedByCap`, never spilling to disk and never dropping interior P/B frames out of a surviving GOP.
  - **Disk mode (`storage=disk`):** seals completed GOPs into immutable chunk files (`ce_replay_buf_p<pid>_s<session>_g<gopId>.rbuf`) in `buffer_dir` (or temp fallback). Chunk writes/renames and `GetDiskFreeSpaceExW` free-space checks run outside the ring mutex via generation-checked pending seals. Active snapshots pin chunks by `shared_ptr` refcount; `nextGopId` stays strictly monotonic across `clear_after_save` so newly sealed chunks never overwrite pinned files. Enforces `max_disk_mb` and a 1 GiB free-space reserve; `CleanupStaleDiskBuffers` sweeps dead-PID `.rbuf` and `.rbuf.tmp` files only when `OpenProcess` confirms the PID is gone (`ERROR_INVALID_PARAMETER` or non-`STILL_ACTIVE`).
  - **Keyframe cadence:** `VideoEncoder` forces `ResolveReplayKeyframeIntervalSeconds(configured)` (2 s when `keyframe_interval=0`) both during `Init` and when `SetReplayBufferMode` toggles an already-initialized idle encoder (`Stop()` + `ReinitWithSavedConfig`), restoring the original `keyframeInterval` and `liveOutput` when leaving replay mode. Mid-session toggles are rejected by both `MediaEngine::SetReplayBuffer` and `VideoEncoder::SetReplayBufferMode`.
  - **Sample-exact A/V remux (`WriteSnapshotToFile`):** runs asynchronously on `VideoEncoderReplayState`'s save worker thread (guarded by `saveMutex`), without pausing ring intake. Carries one preceding GOP for audio preroll while keeping Pass 1 action slots 1-to-1 with Pass 2 source indices. Rebases video from the first IDR keyframe (`PTS 0`), applies exact byte-slicing with zero container padding for PCM (`BlockAlignedPcm`), and uses `initial_padding`/`trailing_padding`/`AV_PKT_DATA_SKIP_SAMPLES` + preroll for AAC, ALAC, FLAC, and Opus across MKV, MP4, and MOV. Writes via `ReservedCaptureOutput` atomic staging + rename using `capture_replay_<ts>.<ext>` or `<ProfileName>_replay_<ts>.<ext>`.

- **Lifecycle, IPC, C API, and Overlays:**
  - `SHARED_MEMORY_VERSION = 78` (`SM_78_`, `Disc_78`): adds `RecordingStartIntent::ReplayBuffer`, `kCaptureRuntimeFlagRecordingStartReplay`, `kCaptureRuntimeFlagReplayBufferActive`, replay telemetry (`replayBufferedMs`, `replayBufferBytes`, `replayBufferTrimmedByCap`), seqlock-protected clip publication (`PublishReplaySaveResult` / `ReadReplaySaveResult`), and `OverlayNotificationType` values 15–21 (`ReplaySaving`, `ReplaySaved*`, `ReplayFailed`, `ReplayBufferInactive`).
  - Default hotkeys: `CTRL+5` (`save_replay`, `HOTKEY_ID_SAVE_REPLAY = 6`) and `CTRL+6` (`toggle_replay`, `HOTKEY_ID_TOGGLE_REPLAY = 7`).
  - C API (`CE_API_VERSION` 2.2): `CE_MODE_REPLAY_BUFFER`, `ce_replay_save()`, `CE_EVENT_REPLAY_SAVED`, `CE_HOTKEY_SAVE_REPLAY`, `CE_HOTKEY_TOGGLE_REPLAY`.
  - Seamless handoff: starting or toggling a regular recording while Replay Buffer is active stops the buffer (draining one final `PollReplaySave` pass so an in-flight save is never lost), starts the recording, and auto-resumes Replay Buffer when the recording finishes cleanly (`resume_after_recording=true`; cleared on failure/helper loss).
  - Clean replay stop leaves `lastFinalization` at `Status::kNone` (exit 0) and clears any pending `RecordingFinalizing` notice on `liveSharedMem` (fallback `pSharedMem`).
  - Overlays share a single notification gate `ce::pseudo_overlay::AllowsOverlayNotification` in `common/overlay/pseudo_overlay_visibility.h`: replay notifications show in `Idle`, `StartingReplay`, and `ReplayBuffering`; in-game overlay renders teal `REPLAY` / `REPLAY MM:SS` (plus overload warning) without a red chip; desktop indicator renders a teal dot plus replay status text.

## Open questions / verification status

- Pending: native compilation, GoogleTest suite execution (including `test_replay_buffer_mux.cpp` codec/container matrix), lint ratchet, and installer packaging — blocked in this isolated T3 worktree because fresh MSYS2 bootstrap fails on upstream-removed `mingw-w64-i686-vulkan-headers`/`mingw-w64-i686-vulkan-loader` and pre-existing worktrees may not be touched.
