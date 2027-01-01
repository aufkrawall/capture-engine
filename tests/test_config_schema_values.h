#pragma once

// Where each settings key ends up in the loaded configuration, for the schema drift test.
//
// tests/test_config_schema_completeness.cpp loads one document that sets a key to the schema's default and
// one that says nothing about it, and requires the two loads to agree. This table is what it compares: one
// reader per key, returning the field the loader writes for that key in a form that compares stably between
// the two loads (a boolean as true/false, a number in its shortest decimal form, a colour as its six RGB
// digits, a hotkey in the config's own spelling).
//
// A key without a reader is not untested. The test compares the whole table as one text blob for every key,
// so a default that changes anything the table can see fails; a reader only makes the report for that one key
// direct. Keys the loader consumes without leaving a trace in AppConfig (the live-stream destination and the
// profile-local legacy injection spellings) therefore have none: no reader could state their value.

#include "common/config/config.h"

#include <cmath>
#include <cstdio>
#include <cstdint>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace ce::test::schema_values {

inline std::string Text(bool value) {
    return value ? "true" : "false";
}

inline std::string Number(double value) {
    char text[64] = {};
    std::snprintf(text, sizeof(text), "%.3f", value);
    return text;
}

inline std::string Number(float value) {
    return Number(static_cast<double>(value));
}

template <typename T>
    requires std::is_integral_v<T>
inline std::string Number(T value) {
    return std::to_string(value);
}

inline std::string Raw(const std::string& value) {
    return value;
}

inline std::string Raw(const char* value) {
    return value ? std::string(value) : std::string();
}

// The overlay stores a colour as 0xAABBGGRR; config.ini spells the six RGB digits.
inline std::string HexColor(uint32_t color) {
    char text[16] = {};
    std::snprintf(text, sizeof(text), "%02X%02X%02X", static_cast<unsigned>(color & 0xFFu),
                  static_cast<unsigned>((color >> 8) & 0xFFu), static_cast<unsigned>((color >> 16) & 0xFFu));
    return text;
}

// The overlay's optional colours: 0 is the loader's auto.
inline std::string AutoHexColor(uint32_t color) {
    return color == 0 ? std::string("auto") : HexColor(color);
}

inline std::string Resolution(uint32_t width, uint32_t height) {
    return std::to_string(width) + "x" + std::to_string(height);
}

// The config's own hotkey spelling, lowercase: "ctrl+9", "f9", or empty for a disabled key.
inline std::string HotkeyText(const AppConfig::HotkeyConfig& hotkey) {
    std::string text;
    for (const auto& [isSet, name] : {std::pair{hotkey.ctrl, "ctrl"}, std::pair{hotkey.alt, "alt"},
                                      std::pair{hotkey.shift, "shift"}, std::pair{hotkey.win, "win"}}) {
        if (isSet) {
            if (!text.empty())
                text += '+';
            text += name;
        }
    }
    std::string key;
    if (hotkey.vkey >= '0' && hotkey.vkey <= '9')
        key = std::string(1, static_cast<char>(hotkey.vkey));
    else if (hotkey.vkey >= 'A' && hotkey.vkey <= 'Z')
        key = std::string(1, static_cast<char>('a' + (hotkey.vkey - 'A')));
    else if (hotkey.vkey >= VK_F1 && hotkey.vkey <= VK_F24)
        key = "f" + std::to_string(hotkey.vkey - VK_F1 + 1);
    else if (hotkey.vkey == VK_OEM_MINUS)
        key = "minus";
    else if (hotkey.vkey != 0)
        key = "vk" + std::to_string(hotkey.vkey);
    if (key.empty())
        return text;
    if (!text.empty())
        text += '+';
    text += key;
    return text;
}

inline const ApplicationProfile* ProfileOrNull(const AppConfig& config) {
    return config.applicationProfiles.empty() ? nullptr : &config.applicationProfiles.front();
}

// The one source of a kind, or nullptr: the drift test's document declares at most one of each.
inline const AudioConfig* AudioOrNull(const AppConfig& config, AudioConfig::SourceType type) {
    for (const AudioConfig& source : config.audioSources) {
        if (source.sourceType == type)
            return &source;
    }
    return nullptr;
}

inline std::string AudioEnabled(const AppConfig& config, AudioConfig::SourceType type) {
    const AudioConfig* source = AudioOrNull(config, type);
    return source ? Text(source->enabled) : "absent";
}

inline std::string AudioDevice(const AppConfig& config, AudioConfig::SourceType type) {
    const AudioConfig* source = AudioOrNull(config, type);
    return source ? Raw(source->device) : "absent";
}

inline std::string AudioTracks(const AppConfig& config, AudioConfig::SourceType type) {
    const AudioConfig* source = AudioOrNull(config, type);
    if (!source)
        return "absent";
    std::string text;
    for (const int track : source->tracks) {
        if (!text.empty())
            text += ',';
        text += std::to_string(track);
    }
    return text;
}

inline std::string AudioCodec(const AppConfig& config, AudioConfig::SourceType type) {
    const AudioConfig* source = AudioOrNull(config, type);
    return source ? Raw(source->codec) : "absent";
}

inline std::string AudioBitrate(const AppConfig& config, AudioConfig::SourceType type) {
    const AudioConfig* source = AudioOrNull(config, type);
    return source ? Number(source->bitrate) : "absent";
}

inline std::string AudioSampleRate(const AppConfig& config, AudioConfig::SourceType type) {
    const AudioConfig* source = AudioOrNull(config, type);
    return source ? Raw(source->sampleRate) : "absent";
}

inline std::string AudioBitDepth(const AppConfig& config, AudioConfig::SourceType type) {
    const AudioConfig* source = AudioOrNull(config, type);
    return source ? Raw(source->bitDepth) : "absent";
}

inline std::string AudioDownmix(const AppConfig& config, AudioConfig::SourceType type) {
    const AudioConfig* source = AudioOrNull(config, type);
    return source ? Text(source->downmix) : "absent";
}

inline std::string AudioLatency(const AppConfig& config, AudioConfig::SourceType type) {
    const AudioConfig* source = AudioOrNull(config, type);
    return source ? Number(source->captureLatencyMs) : "absent";
}

inline std::string AudioProcess(const AppConfig& config) {
    const AudioConfig* source = AudioOrNull(config, AudioConfig::AppAudio);
    return source ? Raw(source->processName) : "absent";
}

inline std::string AudioProcessId(const AppConfig& config, AudioConfig::SourceType type) {
    const AudioConfig* source = AudioOrNull(config, type);
    return source ? Number(source->processId) : "absent";
}

inline std::string ProfileProcess(const AppConfig& config) {
    const ApplicationProfile* profile = ProfileOrNull(config);
    return profile ? Raw(profile->target.pattern) : "absent";
}

inline std::string ProfileWindowTitle(const AppConfig& config) {
    const ApplicationProfile* profile = ProfileOrNull(config);
    return profile ? Raw(profile->target.windowName) : "absent";
}

inline std::string ProfileWindowMatch(const AppConfig& config) {
    const ApplicationProfile* profile = ProfileOrNull(config);
    return profile ? Number(static_cast<int>(profile->target.mode)) : "absent";
}

inline std::string ProfileDllInjection(const AppConfig& config) {
    const ApplicationProfile* profile = ProfileOrNull(config);
    return profile ? Number(static_cast<int>(profile->dllInjection)) : "absent";
}

inline std::string ProfileVideoCapture(const AppConfig& config) {
    const ApplicationProfile* profile = ProfileOrNull(config);
    return profile ? Number(static_cast<int>(profile->resolvedVideoCapture)) : "absent";
}

inline std::string ProfileMonitor(const AppConfig& config) {
    const ApplicationProfile* profile = ProfileOrNull(config);
    return profile ? Raw(profile->captureMonitor) : "absent";
}

// The command the profile's own `launch=` line names. A profile without the line and one with an empty line both read
// as the empty text, which is what the schema declares as the key's default.
inline std::string ProfileLaunchCommand(const AppConfig& config) {
    const ApplicationProfile* profile = ProfileOrNull(config);
    return profile ? Raw(profile->launchCommand) : "absent";
}

// One entry per key the loaded configuration can show.
struct ValueReader {
    const char* section;
    const char* key;
    std::string (*read)(const AppConfig&);
};

inline const std::vector<ValueReader>& Readers() {
    static const std::vector<ValueReader> readers = {
        {"AMF", "aq_strength", [](const AppConfig& c) { return Number(c.video.amfAqStrength); }},
        {"AMF", "async_depth", [](const AppConfig& c) { return Number(c.video.amfAsyncDepth); }},
        {"AMF", "b_ref_mode", [](const AppConfig& c) { return Raw(c.video.amfBRefMode); }},
        {"AMF", "enforce_hrd", [](const AppConfig& c) { return Text(c.video.amfEnforceHrd); }},
        {"AMF", "filler_data", [](const AppConfig& c) { return Text(c.video.amfFillerData); }},
        {"AMF", "high_motion_quality_boost",
         [](const AppConfig& c) { return Text(c.video.amfHighMotionQualityBoost); }},
        {"AMF", "lookahead", [](const AppConfig& c) { return Raw(c.video.amfLookahead); }},
        {"AMF", "preanalysis", [](const AppConfig& c) { return Raw(c.video.amfPreanalysis); }},
        {"AMF", "preencode", [](const AppConfig& c) { return Text(c.video.amfPreencode); }},
        {"AMF", "preset", [](const AppConfig& c) { return Raw(c.video.amfPreset); }},
        {"AMF", "qp", [](const AppConfig& c) { return Number(c.video.amfQp); }},
        {"AMF", "spatial_aq", [](const AppConfig& c) { return Text(c.video.amfSpatialAq); }},
        {"AMF", "temporal_aq", [](const AppConfig& c) { return Text(c.video.amfTemporalAq); }},
        {"AMF", "usage", [](const AppConfig& c) { return Raw(c.video.amfUsage); }},
        {"AppAudio.*", "bit_depth", [](const AppConfig& c) { return AudioBitDepth(c, AudioConfig::AppAudio); }},
        {"AppAudio.*", "bitrate", [](const AppConfig& c) { return AudioBitrate(c, AudioConfig::AppAudio); }},
        {"AppAudio.*", "capture_latency_ms", [](const AppConfig& c) { return AudioLatency(c, AudioConfig::AppAudio); }},
        {"AppAudio.*", "codec", [](const AppConfig& c) { return AudioCodec(c, AudioConfig::AppAudio); }},
        {"AppAudio.*", "downmix", [](const AppConfig& c) { return AudioDownmix(c, AudioConfig::AppAudio); }},
        {"AppAudio.*", "enabled", [](const AppConfig& c) { return AudioEnabled(c, AudioConfig::AppAudio); }},
        {"AppAudio.*", "process", [](const AppConfig& c) { return AudioProcess(c); }},
        {"AppAudio.*", "process_id", [](const AppConfig& c) { return AudioProcessId(c, AudioConfig::AppAudio); }},
        {"AppAudio.*", "sample_rate", [](const AppConfig& c) { return AudioSampleRate(c, AudioConfig::AppAudio); }},
        {"AppAudio.*", "track", [](const AppConfig& c) { return AudioTracks(c, AudioConfig::AppAudio); }},
        {"AudioSync", "audio_capture_latency_ms", [](const AppConfig& c) { return Number(c.audioCaptureLatencyMs); }},
        {"AudioSync", "audio_latency_autodetect", [](const AppConfig& c) { return Text(c.audioLatencyAutodetect); }},
        {"AudioSync", "mic_capture_latency_ms", [](const AppConfig& c) { return Number(c.micCaptureLatencyMs); }},
        {"AudioSync", "screen_grab_queue_compensation",
         [](const AppConfig& c) { return Text(c.screenGrabQueueCompensation); }},
        {"Benchmark", "duration_seconds", [](const AppConfig& c) { return Number(c.benchmark.durationSeconds); }},
        {"Benchmark", "output_dir", [](const AppConfig& c) { return Raw(c.benchmark.outputDir); }},
        {"Benchmark", "start_delay_seconds", [](const AppConfig& c) { return Number(c.benchmark.startDelaySeconds); }},
        {"Capture", "auto_fullscreen_capture",
     [](const AppConfig& c) {
         return Raw(c.autoFullscreenPrefersDxgiDup ? std::string("dxgi_dup") : std::string("wgc_window"));
     }},
        {"Capture", "black_when_no_fullscreen_focus",
         [](const AppConfig& c) { return Text(c.blackWhenNoFullscreenFocus); }},
        {"Capture", "capture_method", [](const AppConfig& c) { return Raw(c.captureMethod); }},
        {"Capture", "monitor", [](const AppConfig& c) { return Raw(c.captureMonitor); }},
        {"Capture", "wgc_window_detection", [](const AppConfig& c) { return Number(c.wgcWindowTitles.size()); }},
        {"DesktopOverlay", "always_render", [](const AppConfig& c) { return Text(c.pseudoOverlay.alwaysRender); }},
        {"DesktopOverlay", "always_render_only_when_game",
         [](const AppConfig& c) { return Text(c.pseudoOverlay.alwaysRenderOnlyWhenGame); }},
        {"DesktopOverlay", "coexist_with_inject",
         [](const AppConfig& c) { return Text(c.pseudoOverlay.coexistWithInject); }},
        {"DesktopOverlay", "enabled", [](const AppConfig& c) { return Text(c.pseudoOverlay.enabled); }},
        {"DesktopOverlay", "foreground_acquire_grace_ms",
         [](const AppConfig& c) { return Number(c.pseudoOverlay.foregroundAcquireGraceMs); }},
        {"DesktopOverlay", "mode", [](const AppConfig& c) { return Number(c.pseudoOverlay.mode); }},
        {"DesktopOverlay", "pad", [](const AppConfig& c) { return Number(c.pseudoOverlay.pad); }},
        {"DesktopOverlay", "pos", [](const AppConfig& c) { return Number(c.pseudoOverlay.pos); }},
        {"DesktopOverlay", "process_list", [](const AppConfig& c) { return Raw(c.pseudoOverlay.processList); }},
        {"DesktopOverlay", "show_encoder_overload_warnings",
         [](const AppConfig& c) { return Text(c.pseudoOverlay.showEncoderOverloadWarn); }},
        {"DesktopOverlay", "size", [](const AppConfig& c) { return Number(c.pseudoOverlay.size); }},
        {"Diagnostics", "display_stall_trace", [](const AppConfig& c) { return Text(c.displayStallTrace); }},
        {"Diagnostics", "dx12_focus_analysis", [](const AppConfig& c) { return Text(c.overlay.dx12FocusAnalysis); }},
        {"Diagnostics", "overlay_observer_only", [](const AppConfig& c) { return Text(c.overlay.observerOnly); }},
        {"Diagnostics", "overlay_observer_policy_only",
         [](const AppConfig& c) { return Text(c.overlay.observerPolicyOnly); }},
        {"Diagnostics", "overlay_observer_startup_present_only",
         [](const AppConfig& c) { return Text(c.overlay.observerStartupPresentOnly); }},
        {"Diagnostics", "wgc_skip_split_device_flush",
         [](const AppConfig& c) { return Text(c.wgcSkipSplitDeviceFlush); }},
        {"Diagnostics", "wgc_video_memory_reservation",
         [](const AppConfig& c) { return Raw(c.wgcVideoMemoryReservation); }},
        {"DLSS", "dlss_auto_exposure", [](const AppConfig& c) { return Raw(c.graphics.dlssAutoExposure); }},
        {"DLSS", "dlss_debug_overlay", [](const AppConfig& c) { return Raw(c.graphics.dlssDebugOverlay); }},
        {"DLSS", "dlss_exposure_normalization",
         [](const AppConfig& c) { return Raw(c.graphics.dlssExposureNormalization); }},
        {"DLSS", "dlss_fg_dll_path", [](const AppConfig& c) { return Raw(c.graphics.dlssFgDllPath); }},
        {"DLSS", "dlss_fg_dynamic_max", [](const AppConfig& c) { return Raw(c.graphics.dlssFgDynamicMax); }},
        {"DLSS", "dlss_fg_factor", [](const AppConfig& c) { return Raw(c.graphics.dlssFgFactor); }},
        {"DLSS", "dlss_fg_fixed_count", [](const AppConfig& c) { return Raw(c.graphics.dlssFgFixedCount); }},
        {"DLSS", "dlss_fg_mode", [](const AppConfig& c) { return Raw(c.graphics.dlssFgMode); }},
        {"DLSS", "dlss_fg_preset", [](const AppConfig& c) { return Raw(c.graphics.dlssFgPreset); }},
        {"DLSS", "dlss_fg_target_fps", [](const AppConfig& c) { return Raw(c.graphics.dlssFgTargetFps); }},
        {"DLSS", "dlss_preset_balanced", [](const AppConfig& c) { return Raw(c.graphics.dlssPresetBalanced); }},
        {"DLSS", "dlss_preset_dlaa", [](const AppConfig& c) { return Raw(c.graphics.dlssPresetDLAA); }},
        {"DLSS", "dlss_preset_performance", [](const AppConfig& c) { return Raw(c.graphics.dlssPresetPerformance); }},
        {"DLSS", "dlss_preset_quality", [](const AppConfig& c) { return Raw(c.graphics.dlssPresetQuality); }},
        {"DLSS", "dlss_preset_ultra_performance",
         [](const AppConfig& c) { return Raw(c.graphics.dlssPresetUltraPerformance); }},
        {"DLSS", "dlss_preset_ultra_quality",
         [](const AppConfig& c) { return Raw(c.graphics.dlssPresetUltraQuality); }},
        {"DLSS", "dlss_rr_dll_path", [](const AppConfig& c) { return Raw(c.graphics.dlssRrDllPath); }},
        {"DLSS", "dlss_rr_preset", [](const AppConfig& c) { return Raw(c.graphics.dlssRRPreset); }},
        {"DLSS", "dlss_rr_preset_balanced", [](const AppConfig& c) { return Raw(c.graphics.dlssRRPresetBalanced); }},
        {"DLSS", "dlss_rr_preset_dlaa", [](const AppConfig& c) { return Raw(c.graphics.dlssRRPresetDLAA); }},
        {"DLSS", "dlss_rr_preset_performance",
         [](const AppConfig& c) { return Raw(c.graphics.dlssRRPresetPerformance); }},
        {"DLSS", "dlss_rr_preset_quality", [](const AppConfig& c) { return Raw(c.graphics.dlssRRPresetQuality); }},
        {"DLSS", "dlss_rr_preset_ultra_performance",
         [](const AppConfig& c) { return Raw(c.graphics.dlssRRPresetUltraPerformance); }},
        {"DLSS", "dlss_rr_preset_ultra_quality",
         [](const AppConfig& c) { return Raw(c.graphics.dlssRRPresetUltraQuality); }},
        {"DLSS", "dlss_sharpening", [](const AppConfig& c) { return Raw(c.graphics.dlssSharpening); }},
        {"DLSS", "dlss_sr_dll_path", [](const AppConfig& c) { return Raw(c.graphics.dlssSrDllPath); }},
        {"DLSS", "dlss_sr_preset", [](const AppConfig& c) { return Raw(c.graphics.dlssSRPreset); }},
        {"DLSS", "ngx_log", [](const AppConfig& c) { return Raw(c.graphics.ngxLog); }},
        {"DLSS", "ngx_ota", [](const AppConfig& c) { return Raw(c.graphics.ngxOta); }},
        {"DLSS", "streamline_dll_path", [](const AppConfig& c) { return Raw(c.graphics.streamlineDllPath); }},
        {"DLSS", "streamline_upgrade", [](const AppConfig& c) { return Text(c.graphics.streamlineUpgrade); }},
        {"FaceCamera", "border_color",
         [](const AppConfig& c) { return HexColor(0xFF000000u | c.video.faceCamera.borderColorRgb); }},
        {"FaceCamera", "border_width_percent",
         [](const AppConfig& c) { return Number(c.video.faceCamera.borderWidthPercent); }},
        {"FaceCamera", "corner_radius_percent",
         [](const AppConfig& c) { return Number(c.video.faceCamera.cornerRadiusPercent); }},
        {"FaceCamera", "crop", [](const AppConfig& c) { return Number(static_cast<int>(c.video.faceCamera.crop)); }},
        {"FaceCamera", "device", [](const AppConfig& c) { return Raw(c.video.faceCamera.device); }},
        {"FaceCamera", "enabled", [](const AppConfig& c) { return Text(c.video.faceCamera.enabled); }},
        {"FaceCamera", "fps", [](const AppConfig& c) { return Number(c.video.faceCamera.requestedFps); }},
        {"FaceCamera", "margin_percent", [](const AppConfig& c) { return Number(c.video.faceCamera.marginPercent); }},
        {"FaceCamera", "mirror", [](const AppConfig& c) { return Text(c.video.faceCamera.mirror); }},
        {"FaceCamera", "opacity_percent",
         [](const AppConfig& c) { return Number(c.video.faceCamera.opacity * 100.0f); }},
        {"FaceCamera", "position",
         [](const AppConfig& c) { return Number(static_cast<int>(c.video.faceCamera.position)); }},
        {"FaceCamera", "resolution",
     [](const AppConfig& c) {
         return Resolution(c.video.faceCamera.requestedWidth, c.video.faceCamera.requestedHeight);
     }},
        {"FaceCamera", "shape", [](const AppConfig& c) { return Number(static_cast<int>(c.video.faceCamera.shape)); }},
        {"FaceCamera", "stale_timeout_ms",
         [](const AppConfig& c) { return Number(c.video.faceCamera.staleTimeoutMs); }},
        {"FaceCamera", "width_percent", [](const AppConfig& c) { return Number(c.video.faceCamera.widthPercent); }},
        {"FaceCamera", "x_percent", [](const AppConfig& c) { return Number(c.video.faceCamera.customXPercent); }},
        {"FaceCamera", "y_percent", [](const AppConfig& c) { return Number(c.video.faceCamera.customYPercent); }},
        {"FpsLimiter", "capture_sync_enabled",
         [](const AppConfig& c) { return Text(c.fpsLimiter.captureSyncEnabled); }},
        {"FpsLimiter", "capture_sync_limiter_mode",
         [](const AppConfig& c) { return Number(static_cast<int>(c.fpsLimiter.captureSyncLimiterMode)); }},
        {"FpsLimiter", "capture_sync_multiplier",
         [](const AppConfig& c) { return Number(c.fpsLimiter.captureSyncMultiplier); }},
        {"FpsLimiter", "general_enabled", [](const AppConfig& c) { return Text(c.fpsLimiter.generalEnabled); }},
        {"FpsLimiter", "general_fps", [](const AppConfig& c) { return Number(c.fpsLimiter.generalFps); }},
        {"FpsLimiter", "general_limiter_mode",
         [](const AppConfig& c) { return Number(static_cast<int>(c.fpsLimiter.generalLimiterMode)); }},
        {"General", "debug_logging", [](const AppConfig& c) { return Number(static_cast<int>(c.logLevel)); }},
        {"General", "perf_metrics_logging", [](const AppConfig& c) { return Number(static_cast<int>(c.logLevel)); }},
        {"Graphics", "anisotropic_filtering", [](const AppConfig& c) { return Raw(c.graphics.anisotropicFiltering); }},
        {"Graphics", "backbuffer_count", [](const AppConfig& c) { return Number(c.graphics.backbufferCount); }},
        {"Graphics", "cpu_prerender_limit", [](const AppConfig& c) { return Number(c.graphics.cpuPrerenderLimit); }},
        {"Graphics", "disable_auto_mip_bias", [](const AppConfig& c) { return Text(c.graphics.disableAutoMipBias); }},
        {"Graphics", "display_gamma", [](const AppConfig& c) { return Raw(c.graphics.postProcessDisplayGamma); }},
        {"Graphics", "force_mip_bias_clamp", [](const AppConfig& c) { return Text(c.graphics.forceMipBiasClamp); }},
        {"Graphics", "gamma_source", [](const AppConfig& c) { return Raw(c.graphics.postProcessGammaSource); }},
        {"Graphics", "keep_color_calibration",
         [](const AppConfig& c) { return Text(c.graphics.keepColorCalibration); }},
        {"Graphics", "legacy_d3d_native_overlay",
         [](const AppConfig& c) { return Text(c.graphics.legacyD3DNativeOverlay); }},
        {"Graphics", "mip_bias", [](const AppConfig& c) { return Raw(c.graphics.mipBias); }},
        {"Graphics", "mip_bias_max", [](const AppConfig& c) { return Raw(c.graphics.mipBiasMax); }},
        {"Graphics", "mip_bias_min", [](const AppConfig& c) { return Raw(c.graphics.mipBiasMin); }},
        {"Graphics", "mip_bias_mode", [](const AppConfig& c) { return Raw(c.graphics.mipBiasMode); }},
        {"Graphics", "mip_mapping", [](const AppConfig& c) { return Raw(c.graphics.mipMapping); }},
        {"Graphics", "msaa_samples", [](const AppConfig& c) { return Raw(c.graphics.msaaSamples); }},
        {"Graphics", "nv_lod_spread_fix", [](const AppConfig& c) { return Text(c.graphics.nvLodSpreadFix); }},
        {"Graphics", "sampler_override_mode", [](const AppConfig& c) { return Raw(c.graphics.samplerOverrideMode); }},
        {"Graphics", "sgssaa", [](const AppConfig& c) { return Text(c.graphics.sgssaa); }},
        {"Graphics", "sharpen", [](const AppConfig& c) { return Raw(c.graphics.sharpenMode); }},
        {"Graphics", "sharpen_amount", [](const AppConfig& c) { return Number(c.graphics.sharpenIntensity); }},
        {"Graphics", "sharpen_color_space", [](const AppConfig& c) { return Raw(c.graphics.sharpenColorSpace); }},
        {"Graphics", "sharpen_contrast", [](const AppConfig& c) { return Number(c.graphics.sharpenStrength); }},
        {"Graphics", "vsync_mode", [](const AppConfig& c) { return Raw(c.graphics.vsyncMode); }},
        {"HardwareSensors", "backend", [](const AppConfig& c) { return Raw(c.hardwareSensors.backend); }},
        {"HardwareSensors", "cpu_core_clock", [](const AppConfig& c) { return Raw(c.hardwareSensors.cpuCoreClock); }},
        {"HardwareSensors", "cpu_package_power",
         [](const AppConfig& c) { return Raw(c.hardwareSensors.cpuPackagePower); }},
        {"HardwareSensors", "cpu_temperature",
         [](const AppConfig& c) { return Raw(c.hardwareSensors.cpuTemperature); }},
        {"HardwareSensors", "enabled", [](const AppConfig& c) { return Raw(c.hardwareSensors.enabled); }},
        {"HardwareSensors", "gpu_core_clock", [](const AppConfig& c) { return Raw(c.hardwareSensors.gpuCoreClock); }},
        {"HardwareSensors", "gpu_fan", [](const AppConfig& c) { return Raw(c.hardwareSensors.gpuFan); }},
        {"HardwareSensors", "gpu_hotspot_temperature",
         [](const AppConfig& c) { return Raw(c.hardwareSensors.gpuHotspotTemperature); }},
        {"HardwareSensors", "gpu_memory_temperature",
         [](const AppConfig& c) { return Raw(c.hardwareSensors.gpuMemoryTemperature); }},
        {"HardwareSensors", "gpu_memory_clock",
         [](const AppConfig& c) { return Raw(c.hardwareSensors.gpuMemoryClock); }},
        {"HardwareSensors", "gpu_package_power",
         [](const AppConfig& c) { return Raw(c.hardwareSensors.gpuPackagePower); }},
        {"HardwareSensors", "gpu_temperature",
         [](const AppConfig& c) { return Raw(c.hardwareSensors.gpuTemperature); }},
        {"HardwareSensors", "gpu_voltage", [](const AppConfig& c) { return Raw(c.hardwareSensors.gpuVoltage); }},
        {"HardwareSensors", "poll_interval_ms",
         [](const AppConfig& c) { return Number(c.hardwareSensors.pollIntervalMs); }},
        {"Hotkeys", "audio_only", [](const AppConfig& c) { return HotkeyText(c.hotkeyAudioOnly); }},
        {"Hotkeys", "benchmark", [](const AppConfig& c) { return HotkeyText(c.hotkeyBenchmark); }},
        {"Hotkeys", "save_replay", [](const AppConfig& c) { return HotkeyText(c.hotkeySaveReplay); }},
        {"Hotkeys", "screenshot", [](const AppConfig& c) { return HotkeyText(c.hotkeyScreenshot); }},
        {"Hotkeys", "start_stop", [](const AppConfig& c) { return HotkeyText(c.hotkeyStartStop); }},
        {"Hotkeys", "stream", [](const AppConfig& c) { return HotkeyText(c.hotkeyStream); }},
        {"Hotkeys", "toggle_overlay", [](const AppConfig& c) { return HotkeyText(c.hotkeyToggleOverlay); }},
        {"Hotkeys", "toggle_replay", [](const AppConfig& c) { return HotkeyText(c.hotkeyToggleReplay); }},
        {"Injection", "overlay_whitelist", [](const AppConfig& c) { return Number(c.overlayWhitelist.size()); }},
        {"Injection", "startup_creator_hosts", [](const AppConfig& c) { return Raw(c.startupCreatorHosts); }},
        {"Injection", "whitelist", [](const AppConfig& c) { return Number(c.gameWhitelist.size()); }},
        {"Logging", "crash_dump_dir", [](const AppConfig& c) { return Raw(c.crashDumpDir); }},
        {"Logging", "log_level", [](const AppConfig& c) { return Number(static_cast<int>(c.logLevel)); }},
        {"MediaFoundation", "hw_encoding", [](const AppConfig& c) { return Text(c.video.mfHwEncoding); }},
        {"MediaFoundation", "low_latency", [](const AppConfig& c) { return Text(c.video.mfLowLatency); }},
        {"MediaFoundation", "quality", [](const AppConfig& c) { return Number(c.video.mfQuality); }},
        {"MediaFoundation", "quality_vs_speed", [](const AppConfig& c) { return Number(c.video.mfQualityVsSpeed); }},
        {"MediaFoundation", "rate_control", [](const AppConfig& c) { return Raw(c.video.mfRateControl); }},
        {"MediaFoundation", "scenario", [](const AppConfig& c) { return Raw(c.video.mfScenario); }},
        {"Microphone", "bit_depth", [](const AppConfig& c) { return AudioBitDepth(c, AudioConfig::Microphone); }},
        {"Microphone", "bitrate", [](const AppConfig& c) { return AudioBitrate(c, AudioConfig::Microphone); }},
        {"Microphone", "capture_latency_ms",
         [](const AppConfig& c) { return AudioLatency(c, AudioConfig::Microphone); }},
        {"Microphone", "codec", [](const AppConfig& c) { return AudioCodec(c, AudioConfig::Microphone); }},
        {"Microphone", "device", [](const AppConfig& c) { return AudioDevice(c, AudioConfig::Microphone); }},
        {"Microphone", "downmix", [](const AppConfig& c) { return AudioDownmix(c, AudioConfig::Microphone); }},
        {"Microphone", "enabled", [](const AppConfig& c) { return AudioEnabled(c, AudioConfig::Microphone); }},
        {"Microphone", "sample_rate", [](const AppConfig& c) { return AudioSampleRate(c, AudioConfig::Microphone); }},
        {"Microphone", "track", [](const AppConfig& c) { return AudioTracks(c, AudioConfig::Microphone); }},
        {"Microphone.*", "bit_depth", [](const AppConfig& c) { return AudioBitDepth(c, AudioConfig::Microphone); }},
        {"Microphone.*", "bitrate", [](const AppConfig& c) { return AudioBitrate(c, AudioConfig::Microphone); }},
        {"Microphone.*", "capture_latency_ms",
         [](const AppConfig& c) { return AudioLatency(c, AudioConfig::Microphone); }},
        {"Microphone.*", "codec", [](const AppConfig& c) { return AudioCodec(c, AudioConfig::Microphone); }},
        {"Microphone.*", "device", [](const AppConfig& c) { return AudioDevice(c, AudioConfig::Microphone); }},
        {"Microphone.*", "downmix", [](const AppConfig& c) { return AudioDownmix(c, AudioConfig::Microphone); }},
        {"Microphone.*", "enabled", [](const AppConfig& c) { return AudioEnabled(c, AudioConfig::Microphone); }},
        {"Microphone.*", "sample_rate", [](const AppConfig& c) { return AudioSampleRate(c, AudioConfig::Microphone); }},
        {"Microphone.*", "track", [](const AppConfig& c) { return AudioTracks(c, AudioConfig::Microphone); }},
        {"NVENC", "aq_strength", [](const AppConfig& c) { return Number(c.video.aqStrength); }},
        {"NVENC", "b_ref_mode", [](const AppConfig& c) { return Raw(c.video.bRefMode); }},
        {"NVENC", "lookahead", [](const AppConfig& c) { return Raw(c.video.lookahead); }},
        {"NVENC", "multipass", [](const AppConfig& c) { return Raw(c.video.multipass); }},
        {"NVENC", "preset", [](const AppConfig& c) { return Raw(c.video.preset); }},
        {"NVENC", "qp", [](const AppConfig& c) { return Number(c.video.qp); }},
        {"NVENC", "spatial_aq", [](const AppConfig& c) { return Text(c.video.spatialAq); }},
        {"NVENC", "split_encode", [](const AppConfig& c) { return Raw(c.video.splitEncode); }},
        {"NVENC", "temporal_aq", [](const AppConfig& c) { return Text(c.video.temporalAq); }},
        {"NVENC", "tuning", [](const AppConfig& c) { return Raw(c.video.tuning); }},
        {"Output", "container", [](const AppConfig& c) { return Raw(c.video.container); }},
        {"Output", "local_cache", [](const AppConfig& c) { return Text(c.video.localCache); }},
        {"Output", "local_cache_dir", [](const AppConfig& c) { return Raw(c.video.localCacheDir); }},
        {"Output", "mp4_mode", [](const AppConfig& c) { return Raw(ce::config::Mp4ModeName(c.video.mp4Mode)); }},
        {"Output", "output_dir", [](const AppConfig& c) { return Raw(c.video.outputDir); }},
        {"Output", "screenshot_dir", [](const AppConfig& c) { return Raw(c.screenshotDir); }},
        {"Overlay", "bg_alpha", [](const AppConfig& c) { return Number(c.overlay.bgAlpha); }},
        {"Overlay", "bg_color", [](const AppConfig& c) { return HexColor(c.overlay.bgColor); }},
        {"Overlay", "capture_include_overlay",
         [](const AppConfig& c) { return Text(c.overlay.captureIncludeOverlay); }},
        {"Overlay", "capture_include_third_party_overlays",
         [](const AppConfig& c) { return Text(c.overlay.captureIncludeThirdPartyOverlays); }},
        {"Overlay", "copy_queue_priority", [](const AppConfig& c) { return Raw(c.copyQueuePriority); }},
        {"Overlay", "cpu_color", [](const AppConfig& c) { return AutoHexColor(c.overlay.cpuColor); }},
        {"Overlay", "enabled", [](const AppConfig& c) { return Text(c.overlay.showOverlay); }},
        {"Overlay", "font", [](const AppConfig& c) { return Raw(c.overlay.fontName); }},
        {"Overlay", "font_weight", [](const AppConfig& c) { return Number(c.overlay.fontWeight); }},
        {"Overlay", "fps_color", [](const AppConfig& c) { return HexColor(c.overlay.fpsColor); }},
        {"Overlay", "frametime_color", [](const AppConfig& c) { return HexColor(c.overlay.frametimeColor); }},
        {"Overlay", "frametime_source",
         [](const AppConfig& c) { return Number(static_cast<int>(c.overlay.frameTimeSource)); }},
        {"Overlay", "gpu_color", [](const AppConfig& c) { return AutoHexColor(c.overlay.gpuColor); }},
        {"Overlay", "hdr_paper_white", [](const AppConfig& c) { return Number(c.overlay.hdrPaperWhite); }},
        {"Overlay", "layout", [](const AppConfig& c) { return Number(static_cast<int>(c.overlay.layout)); }},
        {"Overlay", "load_color_high", [](const AppConfig& c) { return AutoHexColor(c.overlay.loadColorHigh); }},
        {"Overlay", "load_color_low", [](const AppConfig& c) { return AutoHexColor(c.overlay.loadColorLow); }},
        {"Overlay", "load_color_med", [](const AppConfig& c) { return AutoHexColor(c.overlay.loadColorMed); }},
        {"Overlay", "padding", [](const AppConfig& c) { return Number(c.overlay.padding); }},
        {"Overlay", "position", [](const AppConfig& c) { return Number(static_cast<int>(c.overlay.position)); }},
        {"Overlay", "scale", [](const AppConfig& c) { return Number(c.overlay.scalePercent); }},
        {"Overlay", "ram_color", [](const AppConfig& c) { return AutoHexColor(c.overlay.ramColor); }},
        {"Overlay", "rounded_corners", [](const AppConfig& c) { return Number(c.overlay.roundedCorners); }},
        {"Overlay", "screenshot_include_overlay",
         [](const AppConfig& c) { return Text(c.overlay.screenshotIncludeOverlay); }},
        {"Overlay", "screenshot_include_third_party_overlays",
         [](const AppConfig& c) { return Text(c.overlay.screenshotIncludeThirdPartyOverlays); }},
        {"Overlay", "show_cpu", [](const AppConfig& c) { return Text(c.overlay.showCPU); }},
        {"Overlay", "show_fg", [](const AppConfig& c) { return Text(c.overlay.showFG); }},
        {"Overlay", "show_fps", [](const AppConfig& c) { return Text(c.overlay.showFPS); }},
        {"Overlay", "show_frametime", [](const AppConfig& c) { return Text(c.overlay.showFrameTime); }},
        {"Overlay", "show_gpu", [](const AppConfig& c) { return Text(c.overlay.showGPU); }},
        {"Overlay", "show_ram", [](const AppConfig& c) { return Text(c.overlay.showRAM); }},
        {"Overlay", "show_recording", [](const AppConfig& c) { return Text(c.overlay.showRecording); }},
        {"Overlay", "show_system_latency", [](const AppConfig& c) { return Text(c.overlay.showSystemLatency); }},
        {"Overlay", "show_vram", [](const AppConfig& c) { return Text(c.overlay.showVRAM); }},
        {"Overlay", "text_color", [](const AppConfig& c) { return HexColor(c.overlay.textColor); }},
        {"Overlay", "text_outline", [](const AppConfig& c) { return Text(c.overlay.textOutline); }},
        {"Overlay", "text_outline_color", [](const AppConfig& c) { return HexColor(c.overlay.textOutlineColor); }},
        {"Overlay", "text_outline_thickness",
         [](const AppConfig& c) { return Number(c.overlay.textOutlineThickness); }},
        {"Overlay", "text_update_interval", [](const AppConfig& c) { return Number(c.overlay.textUpdateInterval); }},
        {"Overlay", "vram_color", [](const AppConfig& c) { return AutoHexColor(c.overlay.vramColor); }},
        {"Overlay", "warn_not_recording", [](const AppConfig& c) { return Text(c.overlay.warnNotRecording); }},
        {"Performance", "gpu_priority", [](const AppConfig& c) { return Number(c.video.gpuPriority); }},
        {"Performance", "gpu_scheduling_priority", [](const AppConfig& c) { return Raw(c.gpuSchedulingPriority); }},
        {"Performance", "process_priority", [](const AppConfig& c) { return Raw(c.processPriority); }},
        {"Profile.*", "audio_bit_depth", [](const AppConfig& c) { return AudioBitDepth(c, AudioConfig::AppAudio); }},
        {"Profile.*", "audio_bitrate", [](const AppConfig& c) { return AudioBitrate(c, AudioConfig::AppAudio); }},
        {"Profile.*", "audio_capture_latency_ms",
         [](const AppConfig& c) { return AudioLatency(c, AudioConfig::AppAudio); }},
        {"Profile.*", "audio_codec", [](const AppConfig& c) { return AudioCodec(c, AudioConfig::AppAudio); }},
        {"Profile.*", "audio_downmix", [](const AppConfig& c) { return AudioDownmix(c, AudioConfig::AppAudio); }},
        {"Profile.*", "audio_enabled", [](const AppConfig& c) { return AudioEnabled(c, AudioConfig::AppAudio); }},
        {"Profile.*", "audio_sample_rate",
         [](const AppConfig& c) { return AudioSampleRate(c, AudioConfig::AppAudio); }},
        {"Profile.*", "audio_track", [](const AppConfig& c) { return AudioTracks(c, AudioConfig::AppAudio); }},
        {"Profile.*", "dll_injection", [](const AppConfig& c) { return ProfileDllInjection(c); }},
        {"Profile.*", "launch", [](const AppConfig& c) { return ProfileLaunchCommand(c); }},
        {"Profile.*", "monitor", [](const AppConfig& c) { return ProfileMonitor(c); }},
        {"Profile.*", "process", [](const AppConfig& c) { return ProfileProcess(c); }},
        {"Profile.*", "video_capture", [](const AppConfig& c) { return ProfileVideoCapture(c); }},
        {"Profile.*", "window_match", [](const AppConfig& c) { return ProfileWindowMatch(c); }},
        {"Profile.*", "window_title", [](const AppConfig& c) { return ProfileWindowTitle(c); }},
        {"QuickSync", "adaptive_b", [](const AppConfig& c) { return Raw(c.video.qsvAdaptiveB); }},
        {"QuickSync", "adaptive_i", [](const AppConfig& c) { return Raw(c.video.qsvAdaptiveI); }},
        {"QuickSync", "async_depth", [](const AppConfig& c) { return Number(c.video.qsvAsyncDepth); }},
        {"QuickSync", "extbrc", [](const AppConfig& c) { return Raw(c.video.qsvExtBrc); }},
        {"QuickSync", "lookahead", [](const AppConfig& c) { return Raw(c.video.qsvLookahead); }},
        {"QuickSync", "low_delay_brc", [](const AppConfig& c) { return Raw(c.video.qsvLowDelayBrc); }},
        {"QuickSync", "low_power", [](const AppConfig& c) { return Raw(c.video.qsvLowPower); }},
        {"QuickSync", "mbbrc", [](const AppConfig& c) { return Raw(c.video.qsvMbbRc); }},
        {"QuickSync", "preset", [](const AppConfig& c) { return Raw(c.video.qsvPreset); }},
        {"QuickSync", "qp", [](const AppConfig& c) { return Number(c.video.qsvQp); }},
        {"QuickSync", "scenario", [](const AppConfig& c) { return Raw(c.video.qsvScenario); }},
        {"ReplayBuffer", "auto_start", [](const AppConfig& c) { return Text(c.replayBuffer.autoStart); }},
        {"ReplayBuffer", "buffer_dir", [](const AppConfig& c) { return Raw(c.replayBuffer.bufferDir); }},
        {"ReplayBuffer", "clear_after_save", [](const AppConfig& c) { return Text(c.replayBuffer.clearAfterSave); }},
        {"ReplayBuffer", "duration_seconds", [](const AppConfig& c) { return Number(c.replayBuffer.durationSeconds); }},
        {"ReplayBuffer", "max_disk_mb",
     [](const AppConfig& c) {
         return Raw(c.replayBuffer.maxDiskAuto ? std::string("auto") : std::to_string(c.replayBuffer.maxDiskMb));
     }},
        {"ReplayBuffer", "max_memory_mb",
     [](const AppConfig& c) {
         return Raw(c.replayBuffer.maxMemoryAuto ? std::string("auto") : std::to_string(c.replayBuffer.maxMemoryMb));
     }},
        {"ReplayBuffer", "output_dir", [](const AppConfig& c) { return Raw(c.replayBuffer.outputDir); }},
        {"ReplayBuffer", "resume_after_recording",
         [](const AppConfig& c) { return Text(c.replayBuffer.resumeAfterRecording); }},
        {"ReplayBuffer", "storage",
         [](const AppConfig& c) { return Number(static_cast<int>(c.replayBuffer.storage)); }},
        {"Runtime", "isolated_helpers", [](const AppConfig& c) { return Number(static_cast<int>(c.helperIsolation)); }},
        {"Screenshot", "capture_method", [](const AppConfig& c) { return Raw(c.screenshotCaptureMethod); }},
        {"Screenshot", "color_space", [](const AppConfig& c) { return Raw(c.screenshotColorSpace); }},
        {"SystemAudio", "bit_depth", [](const AppConfig& c) { return AudioBitDepth(c, AudioConfig::SystemAudio); }},
        {"SystemAudio", "bitrate", [](const AppConfig& c) { return AudioBitrate(c, AudioConfig::SystemAudio); }},
        {"SystemAudio", "capture_latency_ms",
         [](const AppConfig& c) { return AudioLatency(c, AudioConfig::SystemAudio); }},
        {"SystemAudio", "codec", [](const AppConfig& c) { return AudioCodec(c, AudioConfig::SystemAudio); }},
        {"SystemAudio", "device", [](const AppConfig& c) { return AudioDevice(c, AudioConfig::SystemAudio); }},
        {"SystemAudio", "downmix", [](const AppConfig& c) { return AudioDownmix(c, AudioConfig::SystemAudio); }},
        {"SystemAudio", "enabled", [](const AppConfig& c) { return AudioEnabled(c, AudioConfig::SystemAudio); }},
        {"SystemAudio", "sample_rate", [](const AppConfig& c) { return AudioSampleRate(c, AudioConfig::SystemAudio); }},
        {"SystemAudio", "track", [](const AppConfig& c) { return AudioTracks(c, AudioConfig::SystemAudio); }},
        {"SystemAudio.*", "bit_depth", [](const AppConfig& c) { return AudioBitDepth(c, AudioConfig::SystemAudio); }},
        {"SystemAudio.*", "bitrate", [](const AppConfig& c) { return AudioBitrate(c, AudioConfig::SystemAudio); }},
        {"SystemAudio.*", "capture_latency_ms",
         [](const AppConfig& c) { return AudioLatency(c, AudioConfig::SystemAudio); }},
        {"SystemAudio.*", "codec", [](const AppConfig& c) { return AudioCodec(c, AudioConfig::SystemAudio); }},
        {"SystemAudio.*", "device", [](const AppConfig& c) { return AudioDevice(c, AudioConfig::SystemAudio); }},
        {"SystemAudio.*", "downmix", [](const AppConfig& c) { return AudioDownmix(c, AudioConfig::SystemAudio); }},
        {"SystemAudio.*", "enabled", [](const AppConfig& c) { return AudioEnabled(c, AudioConfig::SystemAudio); }},
        {"SystemAudio.*", "sample_rate",
         [](const AppConfig& c) { return AudioSampleRate(c, AudioConfig::SystemAudio); }},
        {"SystemAudio.*", "track", [](const AppConfig& c) { return AudioTracks(c, AudioConfig::SystemAudio); }},
        {"ThirdParty", "custom_dll_paths",
         [](const AppConfig& c) { return Number(c.thirdParty.customDllPaths.size()); }},
        {"ThirdParty", "optiscaler_dll_path", [](const AppConfig& c) { return Raw(c.thirdParty.optiscalerDllPath); }},
        {"ThirdParty", "reshade_dll_path", [](const AppConfig& c) { return Raw(c.thirdParty.reshadeDllPath); }},
        {"ThirdParty", "specialk_dll_path", [](const AppConfig& c) { return Raw(c.thirdParty.specialkDllPath); }},
        {"UE5", "custom_cvar_overrides",
         [](const AppConfig& c) { return Number(c.graphics.ue5CustomCVarOverrideMask); }},
        {"UE5", "depth_of_field", [](const AppConfig& c) { return Number(c.graphics.depthOfField); }},
        {"UE5", "disable_post_processing_effects",
         [](const AppConfig& c) { return Text(c.graphics.disablePostProcessingEffects); }},
        {"UE5", "display_gamma", [](const AppConfig& c) { return Number(c.graphics.displayGamma); }},
        {"UE5", "dlss_super_resolution", [](const AppConfig& c) { return Number(c.graphics.dlssSuperResolution); }},
        {"UE5", "dlss_super_resolution_quality",
         [](const AppConfig& c) { return Number(c.graphics.dlssScreenPercentage); }},
        {"UE5", "force_ray_reconstruction", [](const AppConfig& c) { return Text(c.graphics.forceRayReconstruction); }},
        {"UE5", "hdr_color_gamut", [](const AppConfig& c) { return Number(c.graphics.hdrColorGamut); }},
        {"UE5", "hdr_min_luminance", [](const AppConfig& c) { return Number(c.graphics.hdrMinLuminance); }},
        {"UE5", "hdr_output", [](const AppConfig& c) { return Number(c.graphics.hdrOutput); }},
        {"UE5", "hdr_paper_white", [](const AppConfig& c) { return Number(c.graphics.hdrPaperWhite); }},
        {"UE5", "hdr_peak_luminance", [](const AppConfig& c) { return Number(c.graphics.hdrPeakLuminance); }},
        {"UE5", "hdr_ui_luminance", [](const AppConfig& c) { return Number(c.graphics.hdrUiLuminance); }},
        {"UE5", "internal_anisotropic_filtering",
         [](const AppConfig& c) { return Number(c.graphics.internalAnisotropicFiltering); }},
        {"UE5", "internal_fps_limit", [](const AppConfig& c) { return Number(c.graphics.internalFpsLimit); }},
        {"UE5", "internal_texture_mip_bias",
         [](const AppConfig& c) { return Number(c.graphics.internalTextureMipBias); }},
        {"UE5", "ray_reconstruction_optimal_settings",
         [](const AppConfig& c) { return Number(c.graphics.rayReconstructionOptimalSettings); }},
        {"UE5", "tonemapper_sharpen", [](const AppConfig& c) { return Number(c.graphics.tonemapperSharpen); }},
        {"UI", "first_run_done", [](const AppConfig& c) { return Text(c.ui.firstRunDone); }},
        {"UI", "open_on_launch", [](const AppConfig& c) { return Text(c.ui.openOnLaunch); }},
        {"UI", "show_config_keys", [](const AppConfig& c) { return Text(c.ui.showConfigKeys); }},
        {"Video", "b_frames", [](const AppConfig& c) { return Number(c.video.bFrames); }},
        {"Video", "bit_depth", [](const AppConfig& c) { return Raw(c.video.bitDepth); }},
        {"Video", "bitrate", [](const AppConfig& c) { return Raw(c.video.bitrate); }},
        {"Video", "buffer_size", [](const AppConfig& c) { return Raw(c.video.bufferSize); }},
        {"Video", "capture_cursor", [](const AppConfig& c) { return Text(c.video.captureCursor); }},
        {"Video", "chroma_subsampling", [](const AppConfig& c) { return Raw(c.video.chromaSubsampling); }},
        {"Video", "color_range", [](const AppConfig& c) { return Raw(c.video.colorRange); }},
        {"Video", "color_space", [](const AppConfig& c) { return Raw(c.video.colorSpace); }},
        {"Video", "custom_options", [](const AppConfig& c) { return Raw(c.video.customOptions); }},
        {"Video", "encoder", [](const AppConfig& c) { return Raw(c.video.encoder); }},
        {"Video", "fps", [](const AppConfig& c) { return Number(c.video.fps); }},
        {"Video", "hdr_nominal_peak_nits", [](const AppConfig& c) { return Number(c.video.hdrNominalPeakNits); }},
        {"Video", "keyframe_interval", [](const AppConfig& c) { return Number(c.video.keyframeInterval); }},
        {"Video", "max_bitrate", [](const AppConfig& c) { return Raw(c.video.maxBitrate); }},
        {"Video", "profile", [](const AppConfig& c) { return Raw(c.video.profile); }},
        {"Video", "rate_control", [](const AppConfig& c) { return Raw(c.video.rateControl); }},
        {"Video", "vfr", [](const AppConfig& c) { return Text(c.video.useVFR); }},
        {"Video", "vfr_audio_sync", [](const AppConfig& c) { return Text(c.video.useVFR_AudioSync); }},
        {"VideoScaling", "enabled", [](const AppConfig& c) { return Text(c.video.scaling.enabled); }},
        {"VideoScaling", "output_resolution", [](const AppConfig& c) { return Raw(c.video.scaling.outputResolution); }},
        {"VideoScaling", "quality", [](const AppConfig& c) { return Raw(c.video.scaling.quality); }},
        {"VideoScaling", "sharpness", [](const AppConfig& c) { return Number(c.video.scaling.sharpness); }},
        {"WGC", "wgc_active_delay_uniform_cadence",
         [](const AppConfig& c) { return Text(c.wgcActiveDelayUniformCadence); }},
        {"WGC", "wgc_allow_lossy_bgra8_pool", [](const AppConfig& c) { return Text(c.wgcAllowLossyBgra8Pool); }},
        {"WGC", "wgc_retained_packed_p010", [](const AppConfig& c) { return Text(c.wgcRetainedPackedP010); }},
        {"WGC", "wgc_retained_yuv", [](const AppConfig& c) { return Text(c.wgcRetainedYuv); }},
        {"WGC", "wgc_same_device_capture", [](const AppConfig& c) { return Text(c.wgcSameDeviceCapture); }},
        {"WGC", "wgc_smoothness_buffer_enabled", [](const AppConfig& c) { return Text(c.wgcSmoothnessBufferEnabled); }},
        {"WGC", "wgc_smoothness_buffer_max_ms", [](const AppConfig& c) { return Number(c.wgcSmoothnessBufferMaxMs); }},
        {"WGC", "wgc_smoothness_buffer_vram_budget_mb",
         [](const AppConfig& c) { return Number(c.wgcSmoothnessBufferVramBudgetMb); }},
        {"WGC", "wgc_smoothness_floor_ms",
     [](const AppConfig& c) {
         return Raw(c.wgcSmoothnessFloorAuto ? std::string("auto") : std::to_string(c.wgcSmoothnessFloorMs));
     }},
        {"WindowHeartbeat", "enabled",
         [](const AppConfig& c) { return Text(ProfileOrNull(c) ? ProfileOrNull(c)->windowHeartbeatEnabled : false); }},
    };
    return readers;
}

// nullptr when the key leaves no trace in the loaded configuration.
inline const ValueReader* FindReader(const std::string& section, const std::string& key) {
    for (const ValueReader& reader : Readers()) {
        if (reader.section == section && reader.key == key)
            return &reader;
    }
    return nullptr;
}

// Every readable value, one line per key, in a stable order: the document the test compares between two loads.
inline std::string Dump(const AppConfig& config) {
    std::string text;
    for (const ValueReader& reader : Readers()) {
        text += reader.section;
        text += '.';
        text += reader.key;
        text += '=';
        text += reader.read(config);
        text += '\n';
    }
    return text;
}

}  // namespace ce::test::schema_values
