// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The [Capture], [WGC], [Video], [VideoScaling], [FpsLimiter] and encoder sections of the settings schema:
// what is recorded, at which quality, and by which encoder. Owners: config_load_core.cpp (LoadCoreSettings,
// LoadFpsLimiter) and config_load_overlay.cpp (LoadVideo).
#include "common/config/config_schema_entries.h"
#include "common/config/config_schema_internal.h"
#include "common/config/config_defaults.h"

namespace ce::config::detail {
namespace {

using namespace ce::config::defaults;

// A capture method is normalized by NormalizeCaptureMethod, which rejects anything else. `none` is what an
// application profile uses to state that it deliberately has no video route.
constexpr const char* kCaptureMethodValues[] = {"auto", "inject", "wgc", "dxgi_dup", "none"};
// The two backends for an unhooked fullscreen-like target (`wgc` remains an accepted alias for
// `wgc_window` in the loader, and `true`/`false` are the boolean spellings an older file may carry).
constexpr const char* kAutoFullscreenValues[] = {"dxgi_dup", "wgc_window"};
constexpr const char* kRateControlValues[] = {"VBR", "CBR", "CQ", "CQP"};
constexpr const char* kEncoderProfileValues[] = {"auto", "main", "high", "high10", "main10", "rext"};
constexpr const char* kBitDepthValues[] = {"auto", "8", "10"};
constexpr const char* kColorSpaceValues[] = {"auto", "bt709", "bt2020"};
constexpr const char* kColorRangeValues[] = {"auto", "full", "limited"};
// 422 and 444 are not supported yet, so a page offers only what the encoder path accepts.
constexpr const char* kChromaSubsamplingValues[] = {"auto", "420"};
// Canonical limiter modes (`native` and `nvidia_reflex` remain accepted aliases for `reflex` in ParseLimiterMode).
constexpr const char* kLimiterModeValues[] = {"auto", "basic", "reflex"};
constexpr const char* kScalingQualityValues[] = {"normal", "best"};
constexpr const char* kSplitEncodeValues[] = {"0", "1", "2", "3", "4"};

}  // namespace

std::vector<SchemaEntry> BuildCaptureSchema() {
    std::vector<SchemaEntry> entries;

    // ---- What is captured, and from which display ----
    entries.push_back(WithAliases(Enum("Capture", "capture_method", kCaptureMethod, kCaptureMethodValues),
                                  "General.capture_method"));
    // auto, primary, window, cursor, or id:<stable DisplayConfig id>. The id form is copyable from
    // `CaptureEngine.exe --list-monitors`, so the key stays text.
    entries.push_back(Text("Capture", "monitor", kCaptureMonitor));
    // A WGC/DXGI privacy mask: while no fullscreen-like window is foreground, the captured frames are
    // opaque black. Best effort, never a redaction guarantee.
    entries.push_back(
        Bool("Capture", "black_when_no_fullscreen_focus", kBlackWhenNoFullscreenFocus));
    entries.push_back(WithAliases(Enum("Capture", "auto_fullscreen_capture", kAutoFullscreenCapture,
                                       kAutoFullscreenValues),
                                  "General.auto_fullscreen_capture"));
    // The whitelist pass accepts this list's lines in any section, so the section here only names where a
    // page reads and writes it.
    entries.push_back(List("Capture", "wgc_window_detection", kWgcWindowDetection, kGlobalOnly));

    // ---- WGC behaviour, including the smoothness reservoir ----
    entries.push_back(
        WithAliases(Bool("WGC", "wgc_same_device_capture", kWgcSameDeviceCapture), "General.wgc_same_device_capture"));
    entries.push_back(WithAliases(Bool("WGC", "wgc_active_delay_uniform_cadence", kWgcActiveDelayUniformCadence),
                                  "General.wgc_active_delay_uniform_cadence"));
    entries.push_back(WithAliases(Bool("WGC", "wgc_smoothness_buffer_enabled", kWgcSmoothnessBufferEnabled),
                                  "General.wgc_smoothness_buffer_enabled"));
    entries.push_back(WithAliases(
        Int("WGC", "wgc_smoothness_buffer_max_ms", kWgcSmoothnessBufferMaxMs, kWgcSmoothnessBufferMaxMsMin, nullptr),
        "General.wgc_smoothness_buffer_max_ms"));
    entries.push_back(WithAliases(Int("WGC", "wgc_smoothness_buffer_vram_budget_mb", kWgcSmoothnessBufferVramBudgetMb,
                                      kWgcSmoothnessBufferVramBudgetMbMin, nullptr),
                                  "General.wgc_smoothness_buffer_vram_budget_mb"));
    // These two arrived with the section itself and have no [General] spelling: the load reads them from [WGC]
    // alone, so declaring an older location would claim a read that never happens.
    entries.push_back(Bool("WGC", "wgc_retained_yuv", kWgcRetainedYuv));
    entries.push_back(Bool("WGC", "wgc_retained_packed_p010", kWgcRetainedPackedP010));
    // auto, or an explicit jitter-buffer floor in milliseconds; the loader rejects a value above
    // wgc_smoothness_buffer_max_ms and falls back to auto.
    entries.push_back(
        WithAliases(Text("WGC", "wgc_smoothness_floor_ms", kWgcSmoothnessFloorMs), "General.wgc_smoothness_floor_ms"));
    // The deprecated wgc_prefer_compact_10bit_pool spelling means the same as this key, and the canonical
    // one wins when a file carries both; the loader reports that combination.
    entries.push_back(WithAliases(Bool("WGC", "wgc_allow_lossy_bgra8_pool", kWgcAllowLossyBgra8Pool),
                                  "General.wgc_allow_lossy_bgra8_pool", "wgc_prefer_compact_10bit_pool",
                                  "General.wgc_prefer_compact_10bit_pool"));

    // ---- [Video]: the recording itself ----
    // auto, <codec>_auto, or a named encoder such as hevc_nvenc: a name is used as given.
    entries.push_back(Text("Video", "encoder", kVideoEncoder, kProfileOverridable));
    entries.push_back(Int("Video", "fps", kVideoFps, kVideoFpsMin, kVideoFpsMax));
    entries.push_back(Enum("Video", "rate_control", kVideoRateControl, kRateControlValues));
    // Mbps-suffixed text such as 75Mbps; empty lets the encoder choose (Quick Sync ICQ).
    entries.push_back(Text("Video", "bitrate", kVideoBitrate));
    entries.push_back(Text("Video", "max_bitrate", kVideoMaxBitrate));
    entries.push_back(Text("Video", "buffer_size", kVideoBufferSize));
    // 0 lets the encoder choose (replay sessions then use their own 2 s interval).
    entries.push_back(Int("Video", "keyframe_interval", kVideoKeyframeInterval, nullptr, nullptr));
    entries.push_back(Enum("Video", "profile", kVideoProfile, kEncoderProfileValues));
    entries.push_back(Int("Video", "b_frames", kVideoBFrames, kVideoBFramesMin, kVideoBFramesMax));
    entries.push_back(Text("Video", "custom_options", kVideoCustomOptions));
    entries.push_back(Bool("Video", "capture_cursor", kVideoCaptureCursor));
    // The two VFR paths are deliberately absent from the fresh template: compatibility only.
    entries.push_back(Bool("Video", "vfr", kVideoVfr));
    entries.push_back(Bool("Video", "vfr_audio_sync", kVideoVfrAudioSync));
    entries.push_back(Enum("Video", "bit_depth", kVideoBitDepth, kBitDepthValues));
    entries.push_back(Enum("Video", "color_space", kVideoColorSpace, kColorSpaceValues));
    entries.push_back(Enum("Video", "color_range", kVideoColorRange, kColorRangeValues));
    entries.push_back(Enum("Video", "chroma_subsampling", kVideoChromaSubsampling, kChromaSubsamplingValues));
    entries.push_back(
        Int("Video", "hdr_nominal_peak_nits", kVideoHdrNominalPeakNits, kVideoHdrNominalPeakNitsMin,
            kVideoHdrNominalPeakNitsMax));

    // ---- [VideoScaling] ----
    entries.push_back(WithAliases(Bool("VideoScaling", "enabled", kScalingEnabled), "Scaling.enabled"));
    // native, 720p, 1080p, 1440p, 4k, or an explicit WxH pair.
    entries.push_back(WithDependsOn(
        WithAliases(Text("VideoScaling", "output_resolution", kScalingOutputResolution), "Scaling.output_resolution"),
        "VideoScaling.enabled", "true"));
    // Neither applies at the native size either, which the settings layout states (its depends_on has "except").
    entries.push_back(WithDependsOn(
        WithAliases(Enum("VideoScaling", "quality", kScalingQuality, kScalingQualityValues), "Scaling.quality"),
        "VideoScaling.enabled", "true"));
    entries.push_back(WithDependsOn(
        WithAliases(Int("VideoScaling", "sharpness", kScalingSharpness, kScalingSharpnessMin, kScalingSharpnessMax),
                    "Scaling.sharpness"),
        "VideoScaling.enabled", "true"));
    // The deprecated filter= spelling rewrites quality and sharpness together (lanczos and bicubic only), so
    // an absent key is the empty text rather than a quality name.
    entries.push_back(WithAliases(Text("VideoScaling", "filter", kScalingFilter), "Scaling.filter"));

    // ---- [FpsLimiter] ----
    entries.push_back(
        Bool("FpsLimiter", "capture_sync_enabled", kFpsLimiterCaptureSyncEnabled, kProfileOverridable | kAppliesLive));
    entries.push_back(Int("FpsLimiter", "capture_sync_multiplier", kFpsLimiterCaptureSyncMultiplier,
                          kFpsLimiterCaptureSyncMultiplierMin, kFpsLimiterCaptureSyncMultiplierMax,
                          kProfileOverridable | kAppliesLive));
    entries.push_back(Enum("FpsLimiter", "capture_sync_limiter_mode", kFpsLimiterCaptureSyncLimiterMode,
                           kLimiterModeValues, kProfileOverridable | kAppliesLive));
    entries.push_back(
        Bool("FpsLimiter", "general_enabled", kFpsLimiterGeneralEnabled, kProfileOverridable | kAppliesLive));
    entries.push_back(Int("FpsLimiter", "general_fps", kFpsLimiterGeneralFps, kFpsLimiterGeneralFpsMin,
                          kFpsLimiterGeneralFpsMax, kProfileOverridable | kAppliesLive));
    entries.push_back(Enum("FpsLimiter", "general_limiter_mode", kFpsLimiterGeneralLimiterMode, kLimiterModeValues,
                           kProfileOverridable | kAppliesLive));

    // ---- [NVENC] ----
    entries.push_back(Text("NVENC", "preset", kNvencPreset));
    entries.push_back(Text("NVENC", "tuning", kNvencTuning));
    entries.push_back(Text("NVENC", "multipass", kNvencMultipass));
    entries.push_back(Enum("NVENC", "split_encode", kNvencSplitEncode, kSplitEncodeValues));
    // A quality level is what the quality-driven rate controls aim at; the bitrate-driven ones never read it.
    entries.push_back(WithDependsOn(Int("NVENC", "qp", kNvencQp, nullptr, nullptr), "Video.rate_control", "CQ", "CQP",
                                    "constqp"));
    // The deprecated aq= switch is only the default source of spatial_aq/temporal_aq, so an absent key is
    // the empty text; it is not an alias of either because it feeds both.
    entries.push_back(Text("NVENC", "aq", kNvencAq));
    entries.push_back(Text("NVENC", "lookahead", kNvencLookahead));
    entries.push_back(Bool("NVENC", "spatial_aq", kNvencSpatialAq));
    entries.push_back(Bool("NVENC", "temporal_aq", kNvencTemporalAq));
    entries.push_back(Int("NVENC", "aq_strength", kNvencAqStrength, kNvencAqStrengthMin, kNvencAqStrengthMax));
    entries.push_back(Text("NVENC", "b_ref_mode", kNvencBRefMode));

    // ---- [AMF] ----
    entries.push_back(Text("AMF", "usage", kAmfUsage));
    entries.push_back(Text("AMF", "preset", kAmfPreset));
    entries.push_back(WithDependsOn(Int("AMF", "qp", kAmfQp, kAmfQpMin, kAmfQpMax), "Video.rate_control", "CQ", "CQP",
                                    "constqp", "QVBR"));
    // auto, or 1..42: the loader clamps the numeric form into that range.
    entries.push_back(Text("AMF", "async_depth", kAmfAsyncDepth));
    entries.push_back(Bool("AMF", "preencode", kAmfPreencode));
    entries.push_back(Text("AMF", "preanalysis", kAmfPreanalysis));
    entries.push_back(Text("AMF", "lookahead", kAmfLookahead));
    entries.push_back(Bool("AMF", "spatial_aq", kAmfSpatialAq));
    entries.push_back(Bool("AMF", "temporal_aq", kAmfTemporalAq));
    entries.push_back(Int("AMF", "aq_strength", kAmfAqStrength, kAmfAqStrengthMin, kAmfAqStrengthMax));
    entries.push_back(Bool("AMF", "high_motion_quality_boost", kAmfHighMotionQualityBoost));
    entries.push_back(Text("AMF", "b_ref_mode", kAmfBRefMode));
    entries.push_back(Bool("AMF", "enforce_hrd", kAmfEnforceHrd));
    entries.push_back(Bool("AMF", "filler_data", kAmfFillerData));

    // ---- [QuickSync] ----
    entries.push_back(Text("QuickSync", "preset", kQsvPreset));
    entries.push_back(WithDependsOn(Int("QuickSync", "qp", kQsvQp, kQsvQpMin, kQsvQpMax), "Video.rate_control", "CQ",
                                    "CQP", "constqp", "QVBR", "ICQ"));
    // auto, or 1..64.
    entries.push_back(Text("QuickSync", "async_depth", kQsvAsyncDepth));
    entries.push_back(Text("QuickSync", "low_power", kQsvLowPower));
    entries.push_back(Text("QuickSync", "lookahead", kQsvLookahead));
    entries.push_back(Text("QuickSync", "mbbrc", kQsvMbbRc));
    entries.push_back(Text("QuickSync", "extbrc", kQsvExtBrc));
    entries.push_back(Text("QuickSync", "adaptive_i", kQsvAdaptiveI));
    entries.push_back(Text("QuickSync", "adaptive_b", kQsvAdaptiveB));
    entries.push_back(Text("QuickSync", "low_delay_brc", kQsvLowDelayBrc));
    entries.push_back(Text("QuickSync", "scenario", kQsvScenario));

    // ---- [MediaFoundation] ----
    entries.push_back(Text("MediaFoundation", "rate_control", kMfRateControl));
    entries.push_back(WithDependsOn(Int("MediaFoundation", "quality", kMfQuality, kMfQualityMin, kMfQualityMax),
                                    "MediaFoundation.rate_control", "quality"));
    entries.push_back(Text("MediaFoundation", "scenario", kMfScenario));
    entries.push_back(Bool("MediaFoundation", "hw_encoding", kMfHwEncoding));
    entries.push_back(
        Int("MediaFoundation", "quality_vs_speed", kMfQualityVsSpeed, kMfQualityVsSpeedMin, kMfQualityVsSpeedMax));
    entries.push_back(Bool("MediaFoundation", "low_latency", kMfLowLatency));

    return entries;
}

}  // namespace ce::config::detail
