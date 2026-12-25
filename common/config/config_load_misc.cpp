#include "config_load_internal.h"

namespace {

// [ReplayBuffer] says what a replay session keeps and where it lives. The model in
// replay_buffer_config.h owns every policy (bounds, automatic caps, storage modes); this parse only maps
// the documented spellings onto it.
void LoadReplayBufferSettings(ConfigReader& reader, AppConfig& config) {
    ce::replay::Config replay;
    replay.autoStart = reader.GetBool("ReplayBuffer", "auto_start", false);
    replay.durationSeconds = static_cast<uint32_t>(
        reader.GetBoundedInt("ReplayBuffer", "duration_seconds", static_cast<int>(ce::replay::kDefaultDurationSeconds),
                             static_cast<int>(ce::replay::kMinDurationSeconds),
                             static_cast<int>(ce::replay::kMaxDurationSeconds)));

    const std::string storageMode = reader.GetStr("ReplayBuffer", "storage", "ram");
    // An empty value keeps the model default. A mistyped one warns rather than silently buffering
    // somewhere else: "ram" and "disk" differ in where the footage lives and whether it touches the SSD.
    if (!storageMode.empty() && !ce::replay::TryParseStorageMode(storageMode, replay.storage)) {
        LogInvalidConfigBoundary("ReplayBuffer", "storage", storageMode, "ram");
        replay.storage = ce::replay::StorageMode::kRam;
    }

    replay.bufferDir = reader.GetStr("ReplayBuffer", "buffer_dir", "");
    replay.outputDir = reader.GetStr("ReplayBuffer", "output_dir", "");

    // The caps are read as text, not as integers: "auto" is the documented default and must not turn into
    // an invalid-integer warning on every load. The comparison folds case; the value that reaches the
    // warning is the one the user wrote.
    const std::string maxMemoryMb = reader.GetStr("ReplayBuffer", "max_memory_mb", "auto");
    const std::string maxMemorySpelling = Lowercase(maxMemoryMb);
    int parsedMb = 0;
    if (maxMemorySpelling.empty() || maxMemorySpelling == "auto") {
        replay.maxMemoryAuto = true;
        replay.maxMemoryMb = 0;
    } else if (TryParseInt(maxMemoryMb, parsedMb) && parsedMb >= static_cast<int>(ce::replay::kMinMemoryMb) &&
               parsedMb <= static_cast<int>(ce::replay::kMaxMemoryMb)) {
        replay.maxMemoryAuto = false;
        replay.maxMemoryMb = static_cast<uint32_t>(parsedMb);
    } else {
        LogInvalidConfigBoundary("ReplayBuffer", "max_memory_mb", maxMemoryMb, "auto");
        replay.maxMemoryAuto = true;
        replay.maxMemoryMb = 0;
    }

    const std::string maxDiskMb = reader.GetStr("ReplayBuffer", "max_disk_mb", "auto");
    const std::string maxDiskSpelling = Lowercase(maxDiskMb);
    // 0 is the documented spelling of "no explicit cap" for the disk budget. The RAM budget has no such
    // value: a 0 MB buffer could not hold a single frame, so it is rejected as below the floor.
    if (maxDiskSpelling.empty() || maxDiskSpelling == "auto" || maxDiskSpelling == "0") {
        replay.maxDiskAuto = true;
        replay.maxDiskMb = 0;
    } else if (TryParseInt(maxDiskMb, parsedMb) && parsedMb >= static_cast<int>(ce::replay::kMinDiskMb) &&
               parsedMb <= static_cast<int>(ce::replay::kMaxDiskMb)) {
        replay.maxDiskAuto = false;
        replay.maxDiskMb = static_cast<uint32_t>(parsedMb);
    } else {
        LogInvalidConfigBoundary("ReplayBuffer", "max_disk_mb", maxDiskMb, "auto");
        replay.maxDiskAuto = true;
        replay.maxDiskMb = 0;
    }

    replay.clearAfterSave = reader.GetBool("ReplayBuffer", "clear_after_save", false);
    replay.resumeAfterRecording = reader.GetBool("ReplayBuffer", "resume_after_recording", true);

    config.replayBuffer = replay;
    // The media role receives these settings as [Video].replayBuffer, the encoder's own view of one
    // session. Both have to describe the same buffering.
    config.video.replayBuffer = std::move(replay);
}

// [UI] is the desktop app's own window, not a capture role: whether a normal launch opens it, whether it
// names the config key of every setting, and whether the first-run page still has to be shown. The keys are
// optional and keep their documented defaults (config.h) when absent; a silent launch never opens the window,
// whatever open_on_launch says.
void LoadUiSettings(ConfigReader& reader, AppConfig& config) {
    config.ui.openOnLaunch = reader.GetBool("UI", "open_on_launch", true);
    config.ui.showConfigKeys = reader.GetBool("UI", "show_config_keys", false);
    config.ui.firstRunDone = reader.GetBool("UI", "first_run_done", false);
}

}  // namespace

void LoadDesktopOverlayAndHotkeys(ConfigReader& reader, AppConfig& config, bool pseudoProcessListSet) {
    // Desktop overlay (for WGC capture, no injection)
    config.pseudoOverlay.enabled = reader.GetBoolCompat("DesktopOverlay", "enabled", "pseudo-overlay", "enabled", false);
    config.pseudoOverlay.size =
        reader.GetBoundedIntCompat("DesktopOverlay", "size", "pseudo-overlay", "size", 30, 10, 200);
    config.pseudoOverlay.pad =
        reader.GetBoundedIntCompat("DesktopOverlay", "pad", "pseudo-overlay", "pad", 20, 0, 100);
    config.pseudoOverlay.pos = reader.GetBoundedIntCompat("DesktopOverlay", "pos", "pseudo-overlay", "pos", 0, 0, 3);
    config.pseudoOverlay.mode =
        reader.GetBoundedIntCompat("DesktopOverlay", "mode", "pseudo-overlay", "mode", 0, 0, 3);
    config.pseudoOverlay.alwaysRender =
        reader.GetBoolCompat("DesktopOverlay", "always_render", "pseudo-overlay", "always_render", false);
    config.pseudoOverlay.alwaysRenderOnlyWhenGame = reader.GetBoolCompat(
        "DesktopOverlay", "always_render_only_when_game", "pseudo-overlay", "always_render_only_when_game", false);
    config.pseudoOverlay.showEncoderOverloadWarn =
        reader.GetBoolCompat("DesktopOverlay", "show_encoder_overload_warnings", "pseudo-overlay",
                      "show_encoder_overload_warnings", true);
    config.pseudoOverlay.coexistWithInject =
        reader.GetBoolCompat("DesktopOverlay", "coexist_with_inject", "pseudo-overlay",
                      "coexist_with_inject", false);
    config.pseudoOverlay.foregroundAcquireGraceMs = reader.GetBoundedIntCompat(
        "DesktopOverlay", "foreground_acquire_grace_ms", "pseudo-overlay", "foreground_acquire_grace_ms", 2000, 0,
        10000);
    {
        if (!pseudoProcessListSet) {
            std::string procList =
                reader.GetStrCompat("DesktopOverlay", "process_list", "pseudo-overlay", "process_list", "");
            if (procList.size() > 2048)
                procList.resize(2048);
            config.pseudoOverlay.processList = NormalizePseudoOverlayProcessList(procList);
        } else if (config.pseudoOverlay.processList.size() > 2048) {
            config.pseudoOverlay.processList.resize(2048);
        }
    }

    // Hotkeys
    // Parse hotkey strings like "F9", "Ctrl+Shift+F10", "Alt+Ctrl+R"
    std::string startStopKey = reader.GetStr("Hotkeys", "start_stop", "F9");
    config.hotkeyStartStop = ParseHotkey(startStopKey, "start_stop", "F9");

    // Ensure we have at least one hotkey - fallback to F9 if parsing failed
    if (config.hotkeyStartStop.vkey == 0) {
        config.hotkeyStartStop.vkey = VK_F9;
    }

    // Optional hotkeys are assigned on EVERY load: the controller reloads into its existing
    // AppConfig, so skipping a blank or deleted key kept the previous binding alive after the
    // user removed it. An empty value parses to "disabled" (vkey 0).
    std::string toggleOverlayKey = reader.GetStr("Hotkeys", "toggle_overlay", "");
    config.hotkeyToggleOverlay = ParseHotkey(toggleOverlayKey, "toggle_overlay", "none");

    std::string screenshotKey = reader.GetStr("Hotkeys", "screenshot", "");
    config.hotkeyScreenshot = ParseHotkey(screenshotKey, "screenshot", "none");

    std::string audioOnlyKey = reader.GetStr("Hotkeys", "audio_only", "");
    config.hotkeyAudioOnly = ParseHotkey(audioOnlyKey, "audio_only", "none");

    // A broken optional hotkey stays disabled (there is no code fallback here),
    // so "none" is what the warning has to name.
    std::string benchmarkKey = reader.GetStr("Hotkeys", "benchmark", "CTRL+7");
    config.hotkeyBenchmark = ParseHotkey(benchmarkKey, "benchmark", "none");

    // The replay hotkeys default to a combination, like benchmark: a replay buffer whose footage cannot
    // be saved without editing the config would be a feature nobody finds. Empty still disables them.
    std::string saveReplayKey = reader.GetStr("Hotkeys", "save_replay", "CTRL+5");
    config.hotkeySaveReplay = ParseHotkey(saveReplayKey, "save_replay", "none");

    std::string toggleReplayKey = reader.GetStr("Hotkeys", "toggle_replay", "CTRL+6");
    config.hotkeyToggleReplay = ParseHotkey(toggleReplayKey, "toggle_replay", "none");

    // Unassigned by default: going live is public, so nobody gets a key for it without choosing one.
    std::string streamHotkey = reader.GetStr("Hotkeys", "stream", "");
    config.hotkeyStream = ParseHotkey(streamHotkey, "stream", "none");

    // Benchmark configuration
    config.benchmark.startDelaySeconds =
        static_cast<uint32_t>(reader.GetBoundedInt("Benchmark", "start_delay_seconds", 0, 0, 3600));
    config.benchmark.durationSeconds =
        static_cast<uint32_t>(reader.GetBoundedInt("Benchmark", "duration_seconds", 0, 0, 86400));
    config.benchmark.outputDir = reader.GetStr("Benchmark", "output_dir", "");

    config.screenshotDir = reader.GetStrCompat("Output", "screenshot_dir", "Screenshot", "screenshot_dir", "");
    config.screenshotColorSpace = Lowercase(Trim(reader.GetStr("Screenshot", "color_space", "both")));
    if (config.screenshotColorSpace != "auto" && config.screenshotColorSpace != "bt709" &&
        config.screenshotColorSpace != "both") {
        LogInvalidConfigBoundary("Screenshot", "color_space", config.screenshotColorSpace, "both");
        config.screenshotColorSpace = "both";
    }
    config.screenshotCaptureMethod = Lowercase(Trim(reader.GetStr("Screenshot", "capture_method", "auto")));
    if (config.screenshotCaptureMethod != "auto" && config.screenshotCaptureMethod != "wgc_monitor" &&
        config.screenshotCaptureMethod != "wgc_window") {
        LogInvalidConfigBoundary("Screenshot", "capture_method", config.screenshotCaptureMethod, "auto");
        config.screenshotCaptureMethod = "auto";
    }

    // [ReplayBuffer] has no loader unit of its own, like [Benchmark] and [Screenshot] above.
    LoadReplayBufferSettings(reader, config);

    // [UI] is global app settings like the block above, so it is read last as well.
    LoadUiSettings(reader, config);
}
