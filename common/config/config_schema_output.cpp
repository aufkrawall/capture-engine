// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The output, screenshot, replay-buffer, benchmark, live-stream and hotkey sections of the settings schema:
// where a file goes and what starts a session. Owners: config_load_overlay.cpp (LoadVideo reads [Output]),
// config_load_misc.cpp (LoadDesktopOverlayAndHotkeys) and config_load_streaming.cpp.
#include "common/config/config_schema_entries.h"
#include "common/config/config_schema_internal.h"
#include "common/config/config_defaults.h"

namespace ce::config::detail {
namespace {

using namespace ce::config::defaults;

constexpr const char* kContainerValues[] = {"mkv", "mp4", "mov"};
constexpr const char* kMp4ModeValues[] = {"hybrid", "regular", "fragmented"};
constexpr const char* kScreenshotColorSpaceValues[] = {"both", "auto", "bt709"};
constexpr const char* kScreenshotCaptureMethodValues[] = {"auto", "wgc_monitor", "wgc_window"};
// The storage spellings are folded to the mode, so a page offers the two modes rather than their aliases.
constexpr const char* kReplayStorageValues[] = {"ram", "disk"};
constexpr const char* kStreamingServiceValues[] = {"twitch", "youtube", "custom"};

}  // namespace

std::vector<SchemaEntry> BuildOutputSchema() {
    std::vector<SchemaEntry> entries;

    // ---- [Output]: the file itself ----
    // The live-stream profile forces flv for its session; a container the muxer does not know falls back
    // to Matroska.
    entries.push_back(
        WithAliases(Enum("Output", "container", kOutputContainer, kContainerValues), "Video.container"));
    entries.push_back(WithDependsOn(Enum("Output", "mp4_mode", kOutputMp4Mode, kMp4ModeValues),
                                    "Output.container", "mp4", "mov"));
    // The switch mp4_mode replaced; files that still carry it load without a warning and it changes nothing.
    entries.push_back(Text("Output", "fragmented_mp4", kOutputFragmentedMp4));
    // An empty folder means the `captures` directory beside the executable.
    entries.push_back(WithAliases(Path("Output", "output_dir", kOutputDir), "Video.output_dir"));
    entries.push_back(WithAliases(Path("Output", "screenshot_dir", kOutputScreenshotDir), "Screenshot.screenshot_dir"));
    // What an output drive that is too slow has not taken yet waits on a local drive. The folder does not depend on the
    // switch: a drive that disconnects is bridged there either way. Empty means the user's local app data.
    entries.push_back(Bool("Output", "local_cache", kOutputLocalCache));
    entries.push_back(Path("Output", "local_cache_dir", kOutputLocalCacheDir));

    // ---- [Screenshot]: the colour and capture policy of a still ----
    // both publishes an HDR source as the HDR and the tone-mapped SDR variant under one name seed.
    entries.push_back(Enum("Screenshot", "color_space", kScreenshotColorSpace, kScreenshotColorSpaceValues));
    // auto uses the in-game hook when active; wgc_monitor / wgc_window bypass the hook to capture via WGC.
    entries.push_back(Enum("Screenshot", "capture_method", kScreenshotCaptureMethod, kScreenshotCaptureMethodValues));

    // ---- [ReplayBuffer] ----
    entries.push_back(Bool("ReplayBuffer", "auto_start", kReplayAutoStart));
    entries.push_back(Int("ReplayBuffer", "duration_seconds", kReplayDurationSeconds, kReplayDurationSecondsMin,
                          kReplayDurationSecondsMax));
    entries.push_back(Enum("ReplayBuffer", "storage", kReplayStorage, kReplayStorageValues));
    // Only read when storage is disk; empty means a temporary subfolder.
    entries.push_back(Path("ReplayBuffer", "buffer_dir", kReplayBufferDir));
    // Only read when storage is disk; empty inherits [Output] output_dir.
    entries.push_back(Path("ReplayBuffer", "output_dir", kReplayOutputDir));
    // auto, or an explicit 64..65536 MB cap. The envelope is derived from physical memory by
    // replay_buffer_config.h, which is why the key carries no numeric bound.
    entries.push_back(Text("ReplayBuffer", "max_memory_mb", kReplayMaxMemoryMb));
    // auto, 0, or an explicit 256..1048576 MB cap.
    entries.push_back(Text("ReplayBuffer", "max_disk_mb", kReplayMaxDiskMb));
    entries.push_back(Bool("ReplayBuffer", "clear_after_save", kReplayClearAfterSave));
    entries.push_back(Bool("ReplayBuffer", "resume_after_recording", kReplayResumeAfterRecording));

    // ---- [Benchmark] ----
    entries.push_back(Int("Benchmark", "start_delay_seconds", kBenchmarkStartDelaySeconds,
                          kBenchmarkStartDelaySecondsMin, kBenchmarkStartDelaySecondsMax));
    // 0 means "until the session is stopped by hand".
    entries.push_back(Int("Benchmark", "duration_seconds", kBenchmarkDurationSeconds, kBenchmarkDurationSecondsMin,
                          kBenchmarkDurationSecondsMax));
    entries.push_back(Path("Benchmark", "output_dir", kBenchmarkOutputDir));

    // ---- [Streaming]: every field but enabled is read only while enabled is true ----
    entries.push_back(Bool("Streaming", "enabled", kStreamingEnabled));
    entries.push_back(WithDependsOn(Enum("Streaming", "service", kStreamingService, kStreamingServiceValues),
                                    "Streaming.enabled", "true"));
    // A complete rtmp target that wins over server plus stream_key. BuildLiveStreamTarget forms that same target
    // from the two, so this text holds the stream key whenever a file states the destination in full: an ingest
    // credential, never exported and never logged.
    entries.push_back(WithDependsOn(Text("Streaming", "url", kStreamingUrl, kProfileOverridable | kSecret),
                                    "Streaming.enabled", "true"));
    // The ingest endpoint is a private destination on its own - llm-wiki/live-streaming.md forbids echoing server,
    // url or stream_key - and joined with the key it is the credential itself.
    entries.push_back(WithDependsOn(Text("Streaming", "server", kStreamingServer, kProfileOverridable | kSecret),
                                    "Streaming.enabled", "true"));
    // An ingest credential: never exported and never logged.
    entries.push_back(WithDependsOn(Text("Streaming", "stream_key", kStreamingStreamKey, kProfileOverridable | kSecret),
                                    "Streaming.enabled", "true"));
    entries.push_back(WithDependsOn(Int("Streaming", "video_bitrate", kStreamingVideoBitrate,
                                        kStreamingVideoBitrateMin, kStreamingVideoBitrateMax),
                                    "Streaming.enabled", "true"));
    entries.push_back(WithDependsOn(Int("Streaming", "audio_bitrate", kStreamingAudioBitrate,
                                        kStreamingAudioBitrateMin, kStreamingAudioBitrateMax),
                                    "Streaming.enabled", "true"));
    entries.push_back(WithDependsOn(Int("Streaming", "max_fps", kStreamingMaxFps, kStreamingMaxFpsMin,
                                        kStreamingMaxFpsMax),
                                    "Streaming.enabled", "true"));
    entries.push_back(WithDependsOn(Int("Streaming", "b_frames", kStreamingBFrames, kStreamingBFramesMin,
                                        kStreamingBFramesMax),
                                    "Streaming.enabled", "true"));

    // ---- [Hotkeys]: an empty value disables an optional key; start_stop falls back to F9 ----
    entries.push_back(Hotkey("Hotkeys", "start_stop", kHotkeyStartStop, kProfileOverridable | kAppliesLive));
    entries.push_back(Hotkey("Hotkeys", "toggle_overlay", kHotkeyToggleOverlay, kProfileOverridable | kAppliesLive));
    entries.push_back(Hotkey("Hotkeys", "screenshot", kHotkeyScreenshot, kProfileOverridable | kAppliesLive));
    entries.push_back(Hotkey("Hotkeys", "audio_only", kHotkeyAudioOnly, kProfileOverridable | kAppliesLive));
    entries.push_back(Hotkey("Hotkeys", "benchmark", kHotkeyBenchmark, kProfileOverridable | kAppliesLive));
    entries.push_back(Hotkey("Hotkeys", "save_replay", kHotkeySaveReplay, kProfileOverridable | kAppliesLive));
    entries.push_back(Hotkey("Hotkeys", "toggle_replay", kHotkeyToggleReplay, kProfileOverridable | kAppliesLive));
    entries.push_back(Hotkey("Hotkeys", "stream", kHotkeyStream, kProfileOverridable | kAppliesLive));

    return entries;
}

}  // namespace ce::config::detail
