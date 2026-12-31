#include "config_load_internal.h"
#include "common/config/hardware_sensor_source.h"
#include "common/overlay/overlay_font_policy.h"
#include "common/overlay/overlay_position.h"

namespace {

bool IsAsciiAlphaNumeric(unsigned char ch) {
    return (ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
}

// An encoder queue depth: "auto" (also empty, or a rejected value) is 0, which the option plan
// sizes from the pipeline latency budget at the recording frame rate; minimum-maximum is explicit.
int ReadAutoOrBoundedInt(ConfigReader& reader, const char* section, const char* key, int minimum, int maximum) {
    const std::string raw = NormalizeConfigToken(reader.GetStr(section, key, "auto"));
    int parsed = 0;
    if (raw.empty() || raw == "auto")
        return 0;
    if (TryParseInt(raw, parsed) && parsed >= minimum && parsed <= maximum)
        return parsed;
    LogInvalidConfigBoundary(section, key, raw, "auto");
    return 0;
}

std::string ParseHardwareSensorMode(std::string value) {
    value = NormalizeConfigToken(value);
    if (value == "off" || value == "auto" || value == "on")
        return value;
    LogInvalidConfigBoundary("HardwareSensors", "enabled", value, "auto");
    return "auto";
}

std::string ParseHardwareSensorBackend(std::string value) {
    value = NormalizeConfigToken(value);
    if (value == "auto" || value == "native" || value == "lhm")
        return value;
    LogInvalidConfigBoundary("HardwareSensors", "backend", value, "auto");
    return "auto";
}

bool IsSafeHardwareSensorIdentifier(const std::string& value) {
    if (value.size() < 2 || value.size() > 255 || value.front() != '/')
        return false;
    return std::all_of(value.begin(), value.end(), [](unsigned char ch) {
        return IsAsciiAlphaNumeric(ch) || ch == '/' || ch == '_' || ch == '-' || ch == '.';
    });
}

std::string ParseHardwareSensorSelector(ConfigReader& reader, const char* key, const char* defaultValue) {
    std::string value = reader.GetStr("HardwareSensors", key, defaultValue);
    std::string normalized = NormalizeConfigToken(value);
    if (normalized == "off" || normalized == "auto")
        return normalized;
    // A source that cannot read this value (NVML has no fan speed) is refused like any other unknown word.
    if (ce::hardware_sensors::SourceReads(key, ce::hardware_sensors::ChosenSource(normalized)))
        return normalized;
    if (IsSafeHardwareSensorIdentifier(value))
        return value;
    LogInvalidConfigBoundary("HardwareSensors", key, value, defaultValue);
    return defaultValue;
}

OverlayLayout ParseOverlayLayout(std::string value) {
    value = NormalizeConfigToken(value);
    if (value == "list")
        return OverlayLayout::List;
    if (value == "meters")
        return OverlayLayout::Meters;
    if (value == "strip")
        return OverlayLayout::Strip;
    if (value == "strip_vertical")
        return OverlayLayout::StripVertical;
    if (value != "hero")
        LogInvalidConfigBoundary("Overlay", "layout", value, "hero");
    return OverlayLayout::Hero;
}

// Stays empty for auto. The name reaches GDI, which reads it as a face name and nothing else, so the only
// requirements are that it fits and carries no control characters.
void ParseOverlayFontName(const std::string& value, char (&fontName)[sizeof(OverlayConfig::fontName)]) {
    fontName[0] = '\0';
    const std::string token = NormalizeConfigToken(value);
    if (token.empty() || token == "auto")
        return;
    const bool printable =
        std::all_of(value.begin(), value.end(), [](unsigned char ch) { return ch >= 0x20 && ch != 0x7F; });
    if (!printable || value.size() >= sizeof(fontName)) {
        LogInvalidConfigBoundary("Overlay", "font", value, "auto");
        return;
    }
    value.copy(fontName, value.size());
    fontName[value.size()] = '\0';
}

// 0 for auto, an absent key and a value that is no color.
uint32_t ReadAutoColor(ConfigReader& reader, const char* key) {
    const std::string value = reader.GetStr("Overlay", key, "auto");
    return NormalizeConfigToken(value) == "auto" ? 0u : ParseColor(key, value, 0u);
}

}  // namespace

void LoadOverlay(ConfigReader& reader, AppConfig& config) {
    // Overlay
    config.overlay.showOverlay = reader.GetBool("Overlay", "enabled", true);
    config.overlay.observerOnly =
        reader.GetBoolCompat("Diagnostics", "overlay_observer_only", "Overlay", "observer_only", false);
    config.overlay.observerPolicyOnly =
        reader.GetBoolCompat("Diagnostics", "overlay_observer_policy_only", "Overlay", "observer_policy_only", false);
    config.overlay.observerStartupPresentOnly = reader.GetBoolCompat(
        "Diagnostics", "overlay_observer_startup_present_only", "Overlay", "observer_startup_present_only", false);
    config.overlay.dx12FocusAnalysis =
        reader.GetBoolCompat("Diagnostics", "dx12_focus_analysis", "Overlay", "dx12_focus_analysis", false);
    config.overlay.captureIncludeOverlay = reader.GetBool("Overlay", "capture_include_overlay", true);
    config.overlay.screenshotIncludeOverlay = reader.GetBool("Overlay", "screenshot_include_overlay", true);
    config.overlay.captureIncludeThirdPartyOverlays =
        reader.GetBool("Overlay", "capture_include_third_party_overlays", true);
    config.overlay.screenshotIncludeThirdPartyOverlays =
        reader.GetBool("Overlay", "screenshot_include_third_party_overlays", true);

    config.overlay.position = ce::overlay::ParseOverlayPosition(reader.GetStr("Overlay", "position", "TopLeft"));

    config.overlay.padding = reader.GetBoundedInt("Overlay", "padding", 10, 0, 4096);

    // Display Elements - Defaults similar to MangoHud standard
    config.overlay.showFPS = reader.GetBool("Overlay", "show_fps", true);
    config.overlay.showFrameTime = reader.GetBool("Overlay", "show_frametime", true);
    std::string frameTimeSource = reader.GetStr("Overlay", "frametime_source", "display_change");
    std::transform(frameTimeSource.begin(), frameTimeSource.end(), frameTimeSource.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (frameTimeSource == "presentation") {
        config.overlay.frameTimeSource = FrameTimeSource::Presentation;
    } else {
        if (frameTimeSource != "display_change") {
            LogInvalidConfigBoundary("Overlay", "frametime_source", frameTimeSource, "display_change");
        }
        config.overlay.frameTimeSource = FrameTimeSource::DisplayChange;
    }
    config.overlay.showCPU = reader.GetBool("Overlay", "show_cpu", true);
    config.overlay.showGPU = reader.GetBool("Overlay", "show_gpu", true);
    config.overlay.showRAM = reader.GetBool("Overlay", "show_ram", true);
    config.overlay.showVRAM = reader.GetBool("Overlay", "show_vram", true);
    config.overlay.showRecording = reader.GetBool("Overlay", "show_recording", true);
    config.overlay.warnNotRecording = reader.GetBool("Overlay", "warn_not_recording", false);
    config.overlay.showFG = reader.GetBool("Overlay", "show_fg", true);
    config.overlay.showSystemLatency = reader.GetBool("Overlay", "show_system_latency", true);

    // Layout
    config.overlay.layout = ParseOverlayLayout(reader.GetStr("Overlay", "layout", "hero"));
    ParseOverlayFontName(reader.GetStr("Overlay", "font", "auto"), config.overlay.fontName);
    config.overlay.fontWeight = ReadAutoOrBoundedInt(reader, "Overlay", "font_weight", 100, 900);
    if (reader.GetStr("Overlay", "scale", kMissingConfigValue) != kMissingConfigValue) {
        config.overlay.scalePercent =
            reader.GetBoundedInt("Overlay", "scale", ce::overlay_font::kDefaultScalePercent,
                                 ce::overlay_font::kMinScalePercent, ce::overlay_font::kMaxScalePercent);
    } else {
        // Silent legacy fallback for existing configs that still specify font_size (pixels at 100% DPI).
        const float legacyFontSize = reader.GetBoundedFloat("Overlay", "font_size", 0.0f, 0.0f, 512.0f);
        config.overlay.scalePercent = ce::overlay_font::ScalePercentFromLegacyFontSize(legacyFontSize);
    }
    config.overlay.roundedCorners = reader.GetBoundedFloat("Overlay", "rounded_corners", 8.0f, 0.0f, 1000.0f);

    // Visual Styling - MangoHud Inspired Defaults
    // 0xAABBGGRR format

    // Background: black at 72 %. Over a white scene 50 % leaves a #808080 panel, where pure red text has
    // a contrast of 1.0:1 and white only 3.9:1; 72 % gives white 9.3:1 and the grey labels 5.0:1.
    config.overlay.bgColor = ParseColor("bg_color", reader.GetStr("Overlay", "bg_color", ""), 0xFF000000);
    config.overlay.bgAlpha = reader.GetBoundedFloat("Overlay", "bg_alpha", 0.60f, 0.0f, 1.0f);

    // fps and frametime_color default to B8FA05. The colors of the hardware names and of the load steps are 0 for auto:
    // the overlay then keeps its own scheme (overlay_panel_draw.cpp).
    config.overlay.fpsColor = ParseColor("fps_color", reader.GetStr("Overlay", "fps_color", ""), 0xFF05FAB8);
    config.overlay.cpuColor = ReadAutoColor(reader, "cpu_color");
    config.overlay.gpuColor = ReadAutoColor(reader, "gpu_color");
    config.overlay.ramColor = ReadAutoColor(reader, "ram_color");
    config.overlay.vramColor = ReadAutoColor(reader, "vram_color");
    config.overlay.frametimeColor =
        ParseColor("frametime_color", reader.GetStr("Overlay", "frametime_color", ""), 0xFF05FAB8);
    config.overlay.textColor = ParseColor("text_color", reader.GetStr("Overlay", "text_color", ""), 0xFFFFFFFF);

    // Text Outline
    config.overlay.textOutline = reader.GetBool("Overlay", "text_outline", true);
    config.overlay.textOutlineColor =
        ParseColor("text_outline_color", reader.GetStr("Overlay", "text_outline_color", ""), 0xFF000000);
    config.overlay.textOutlineThickness =
        reader.GetBoundedFloat("Overlay", "text_outline_thickness", 1.5f, 0.0f, 32.0f);

    // A load reading below 50%, from 50%, and from 85%.
    config.overlay.loadColorLow = ReadAutoColor(reader, "load_color_low");
    config.overlay.loadColorMed = ReadAutoColor(reader, "load_color_med");
    config.overlay.loadColorHigh = ReadAutoColor(reader, "load_color_high");

    // Update Interval
    config.overlay.textUpdateInterval = reader.GetBoundedInt("Overlay", "text_update_interval", 500, 0, 60000);

    // HDR
    std::string paperWhiteStr = reader.GetStr("Overlay", "hdr_paper_white", "auto");
    std::transform(paperWhiteStr.begin(), paperWhiteStr.end(), paperWhiteStr.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (paperWhiteStr == "auto") {
        config.overlay.hdrPaperWhite = 0.0f;
    } else {
        float paperWhite = 0.0f;
        if (ce::TryParseFiniteFloat(paperWhiteStr, paperWhite) && paperWhite >= 1.0f && paperWhite <= 10000.0f) {
            config.overlay.hdrPaperWhite = paperWhite;
        } else {
            LogInvalidConfigBoundary("Overlay", "hdr_paper_white", paperWhiteStr, "auto");
            config.overlay.hdrPaperWhite = 0.0f;
        }
    }

    config.hardwareSensors.enabled =
        ParseHardwareSensorMode(reader.GetStr("HardwareSensors", "enabled", "auto"));
    config.hardwareSensors.pollIntervalMs = static_cast<uint32_t>(
        reader.GetBoundedInt("HardwareSensors", "poll_interval_ms", 1000, 250, 10000));
    config.hardwareSensors.backend = ParseHardwareSensorBackend(reader.GetStr("HardwareSensors", "backend", "auto"));
    config.hardwareSensors.cpuTemperature =
        ParseHardwareSensorSelector(reader, "cpu_temperature", "auto");
    config.hardwareSensors.gpuTemperature =
        ParseHardwareSensorSelector(reader, "gpu_temperature", "auto");
    config.hardwareSensors.cpuPackagePower =
        ParseHardwareSensorSelector(reader, "cpu_package_power", "auto");
    config.hardwareSensors.gpuPackagePower =
        ParseHardwareSensorSelector(reader, "gpu_package_power", "auto");
    config.hardwareSensors.gpuFan = ParseHardwareSensorSelector(reader, "gpu_fan", "auto");
    config.hardwareSensors.cpuCoreClock = ParseHardwareSensorSelector(reader, "cpu_core_clock", "auto");
    config.hardwareSensors.gpuCoreClock = ParseHardwareSensorSelector(reader, "gpu_core_clock", "auto");
    config.hardwareSensors.gpuMemoryClock = ParseHardwareSensorSelector(reader, "gpu_memory_clock", "auto");
    config.hardwareSensors.gpuVoltage = ParseHardwareSensorSelector(reader, "gpu_voltage", "auto");
    config.hardwareSensors.gpuHotspotTemperature =
        ParseHardwareSensorSelector(reader, "gpu_hotspot_temperature", "off");
    config.hardwareSensors.gpuMemoryTemperature =
        ParseHardwareSensorSelector(reader, "gpu_memory_temperature", "off");
}

void LoadVideo(ConfigReader& reader, AppConfig& config) {
    // Video
    config.video.encoder = reader.GetStr("Video", "encoder", "auto");
    config.video.fps = reader.GetBoundedInt("Video", "fps", 120, 1, 1000);
    config.video.container = reader.GetStrCompat("Output", "container", "Video", "container", "mkv");
    const std::string mp4Mode = reader.GetStr("Output", "mp4_mode", "hybrid");
    config.video.mp4Mode = ce::config::kDefaultMp4Mode;
    if (!ce::config::ParseMp4Mode(mp4Mode, &config.video.mp4Mode))
        LogInvalidConfigBoundary("Output", "mp4_mode", mp4Mode, "hybrid");
    // The switch mp4_mode replaced. Both of its values lead to hybrid: every config.ini was created with
    // fragmented_mp4=false, so false is no choice of regular files, and true asked for what hybrid does. Read only so
    // that a file which still carries it is not reported for an unknown key.
    (void)reader.GetStr("Output", "fragmented_mp4", "");
    config.video.outputDir = reader.GetStrCompat("Output", "output_dir", "Video", "output_dir", "");
    config.video.localCache = reader.GetBool("Output", "local_cache", true);
    config.video.localCacheDir = reader.GetStr("Output", "local_cache_dir", "");
    config.video.rateControl = reader.GetStr("Video", "rate_control", "VBR");
    config.video.bitrate = reader.GetStr("Video", "bitrate", "75Mbps");
    config.video.maxBitrate = reader.GetStr("Video", "max_bitrate", "150Mbps");
    config.video.bufferSize = reader.GetStr("Video", "buffer_size", "");
    config.video.keyframeInterval = reader.GetInt("Video", "keyframe_interval", 2);
    config.video.profile = reader.GetStr("Video", "profile", "auto");
    config.video.bFrames = reader.GetBoundedInt("Video", "b_frames", 0, 0, 4);
    config.video.customOptions = reader.GetStr("Video", "custom_options", "");
    config.video.captureCursor = reader.GetBool("Video", "capture_cursor", true);
    config.video.useVFR = reader.GetBool("Video", "vfr", false);
    config.video.useVFR_AudioSync = reader.GetBool("Video", "vfr_audio_sync", false);

    // Color & format settings (from [Video] section)
    config.video.bitDepth = reader.GetStr("Video", "bit_depth", "auto");
    config.video.colorSpace = reader.GetStr("Video", "color_space", "auto");
    config.video.colorRange = reader.GetStr("Video", "color_range", "auto");
    config.video.chromaSubsampling = reader.GetStr("Video", "chroma_subsampling", "auto");
    config.video.hdrNominalPeakNits = reader.GetBoundedInt("Video", "hdr_nominal_peak_nits", 1000, 100, 10000);

    // NVENC-specific settings (from [NVENC] section)
    config.video.preset = reader.GetStr("NVENC", "preset", "p1");
    config.video.tuning = reader.GetStr("NVENC", "tuning", "hq");
    config.video.multipass = reader.GetStr("NVENC", "multipass", "disabled");
    config.video.splitEncode = reader.GetStr("NVENC", "split_encode", "0");
    config.video.qp = reader.GetInt("NVENC", "qp", 23);
    config.video.lookahead = reader.GetStr("NVENC", "lookahead", "off");
    const std::string legacyAq = reader.GetStr("NVENC", "aq", "");
    const bool legacyAqEnabled = !legacyAq.empty() && ParseBool(legacyAq);
    config.video.spatialAq = reader.GetBool("NVENC", "spatial_aq", legacyAqEnabled);
    config.video.temporalAq = reader.GetBool("NVENC", "temporal_aq", legacyAqEnabled);
    config.video.aqStrength = reader.GetBoundedInt("NVENC", "aq_strength", 8, 0, 15);
    config.video.bRefMode = reader.GetStr("NVENC", "b_ref_mode", "disabled");

    // AMD AMF settings (from [AMF] section)
    config.video.amfUsage = reader.GetStr("AMF", "usage", "transcoding");
    config.video.amfPreset = reader.GetStr("AMF", "preset", "speed");
    config.video.amfQp = reader.GetBoundedInt("AMF", "qp", 23, 0, 255);
    config.video.amfAsyncDepth = ReadAutoOrBoundedInt(reader, "AMF", "async_depth", 1, 42);
    config.video.amfPreencode = reader.GetBool("AMF", "preencode", false);
    config.video.amfPreanalysis = reader.GetStr("AMF", "preanalysis", "auto");
    config.video.amfLookahead = reader.GetStr("AMF", "lookahead", "off");
    config.video.amfSpatialAq = reader.GetBool("AMF", "spatial_aq", false);
    config.video.amfTemporalAq = reader.GetBool("AMF", "temporal_aq", false);
    config.video.amfAqStrength = reader.GetBoundedInt("AMF", "aq_strength", 1, 0, 2);
    config.video.amfHighMotionQualityBoost = reader.GetBool("AMF", "high_motion_quality_boost", false);
    config.video.amfBRefMode = reader.GetStr("AMF", "b_ref_mode", "auto");
    config.video.amfEnforceHrd = reader.GetBool("AMF", "enforce_hrd", false);
    config.video.amfFillerData = reader.GetBool("AMF", "filler_data", false);

    // Intel oneVPL/Quick Sync settings (from [QuickSync] section)
    config.video.qsvPreset = reader.GetStr("QuickSync", "preset", "veryfast");
    config.video.qsvQp = reader.GetBoundedInt("QuickSync", "qp", 23, 0, 255);
    config.video.qsvAsyncDepth = ReadAutoOrBoundedInt(reader, "QuickSync", "async_depth", 1, 64);
    config.video.qsvLowPower = reader.GetStr("QuickSync", "low_power", "auto");
    config.video.qsvLookahead = reader.GetStr("QuickSync", "lookahead", "off");
    config.video.qsvMbbRc = reader.GetStr("QuickSync", "mbbrc", "auto");
    config.video.qsvExtBrc = reader.GetStr("QuickSync", "extbrc", "auto");
    config.video.qsvAdaptiveI = reader.GetStr("QuickSync", "adaptive_i", "auto");
    config.video.qsvAdaptiveB = reader.GetStr("QuickSync", "adaptive_b", "auto");
    config.video.qsvLowDelayBrc = reader.GetStr("QuickSync", "low_delay_brc", "auto");
    config.video.qsvScenario = reader.GetStr("QuickSync", "scenario", "unknown");

    // Media Foundation encoder settings (from [MediaFoundation] section)
    config.video.mfRateControl = reader.GetStr("MediaFoundation", "rate_control", "pc_vbr");
    config.video.mfQuality = reader.GetBoundedInt("MediaFoundation", "quality", 80, 0, 100);
    config.video.mfScenario = reader.GetStr("MediaFoundation", "scenario", "live_streaming");
    config.video.mfHwEncoding = reader.GetBool("MediaFoundation", "hw_encoding", true);
    config.video.mfQualityVsSpeed = reader.GetBoundedInt("MediaFoundation", "quality_vs_speed", -1, -1, 100);
    config.video.mfLowLatency = reader.GetBool("MediaFoundation", "low_latency", false);

    // GPU scaling
    config.video.scaling.enabled = reader.GetBoolCompat("VideoScaling", "enabled", "Scaling", "enabled", false);
    config.video.scaling.outputResolution =
        reader.GetStrCompat("VideoScaling", "output_resolution", "Scaling", "output_resolution", "native");

    // NEW: Honest configuration
    config.video.scaling.quality = reader.GetStrCompat("VideoScaling", "quality", "Scaling", "quality", "normal");
    std::string sharpnessValue = reader.GetStrCompat("VideoScaling", "sharpness", "Scaling", "sharpness", "");
    bool hasExplicitSharpness = !sharpnessValue.empty();
    config.video.scaling.sharpness =
        hasExplicitSharpness
            ? reader.GetBoundedIntCompat("VideoScaling", "sharpness", "Scaling", "sharpness", 100, 0, 100)
            : 100;

    // Backward compatibility: Convert "filter" to quality/sharpness if "filter"
    // is set and "sharpness" was not explicitly configured.
    std::string legacyFilter = reader.GetStrCompat("VideoScaling", "filter", "Scaling", "filter", "");
    if (!legacyFilter.empty() && legacyFilter != "auto" && !hasExplicitSharpness) {
        std::transform(legacyFilter.begin(), legacyFilter.end(), legacyFilter.begin(),
                       [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        if (legacyFilter == "lanczos") {
            config.video.scaling.quality = "best";
            config.video.scaling.sharpness = 50;
        } else if (legacyFilter == "bicubic") {
            config.video.scaling.quality = "best";
            config.video.scaling.sharpness = 25;
        }
        // bilinear maps to the default (normal/0) or explicit override
    }

    // Parse output resolution string to dimensions
    std::string res = config.video.scaling.outputResolution;
    std::transform(res.begin(), res.end(), res.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });

    if (res == "native" || res.empty()) {
        config.video.scaling.outputWidth = 0;
        config.video.scaling.outputHeight = 0;
    } else if (res == "720p") {
        config.video.scaling.outputWidth = 1280;
        config.video.scaling.outputHeight = 720;
    } else if (res == "1080p") {
        config.video.scaling.outputWidth = 1920;
        config.video.scaling.outputHeight = 1080;
    } else if (res == "1440p" || res == "2k") {
        config.video.scaling.outputWidth = 2560;
        config.video.scaling.outputHeight = 1440;
    } else if (res == "4k" || res == "2160p") {
        config.video.scaling.outputWidth = 3840;
        config.video.scaling.outputHeight = 2160;
    } else {
        // Try to parse WxH format (e.g., "1920x1080")
        size_t xPos = res.find('x');
        if (xPos != std::string::npos) {
            int parsedWidth = 0;
            int parsedHeight = 0;
            if (TryParseInt(res.substr(0, xPos), parsedWidth) && TryParseInt(res.substr(xPos + 1), parsedHeight)) {
                config.video.scaling.outputWidth = parsedWidth;
                config.video.scaling.outputHeight = parsedHeight;
            } else {
                // Invalid format, use native
                config.video.scaling.outputWidth = 0;
                config.video.scaling.outputHeight = 0;
            }
        }
    }

    config.audioSources.clear();
    config.audioRoutes.clear();

}
