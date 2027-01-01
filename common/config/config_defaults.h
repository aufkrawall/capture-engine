// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The one copy of every config.ini default and bound, as the text a config.ini holds.
//
// A default is text because that is what the file contract is: `[Video] fps=120` and an absent fps
// resolve to the same thing, and a settings page has to be able to write both. The schema
// (config_schema_*.cpp) reads the values from here, so a change in one place cannot leave the other
// behind; tests/test_config_schema_completeness.cpp proves each value against the loader.
//
// Two conventions follow from that:
//   - The text is the spelling the loader normalizes to, not merely one it accepts: `false` rather
//     than `off` for a boolean, `2.2` rather than `2,2` for a display curve.
//   - A key whose loader default comes from another key or from its own section number has no single
//     text (a numbered source's default track is N+10, a profile's default audio track follows its
//     position). Those keys carry no default in the schema at all; inventing one here would make the
//     schema claim something the loader does not do.
//
// The bounds are the ones the loader enforces, or clamps to. A key the loader accepts as "auto" or as
// a bounded number therefore has no bound here: the schema's min/max describe a numeric type, and the
// accepted range of the number is stated beside the constant instead.

namespace ce::config::defaults {

// ---- [Capture] and the shared capture switches (config_load_core.cpp LoadCoreSettings) ----
inline constexpr const char* kCaptureMethod = "auto";
inline constexpr const char* kCaptureMonitor = "auto";
inline constexpr const char* kBlackWhenNoFullscreenFocus = "false";
inline constexpr const char* kAutoFullscreenCapture = "dxgi_dup";
// A line-oriented list of window titles the whitelist pass accepts in any section.
inline constexpr const char* kWgcWindowDetection = "";

// ---- [WGC] ----
inline constexpr const char* kWgcSameDeviceCapture = "true";
inline constexpr const char* kWgcActiveDelayUniformCadence = "true";
inline constexpr const char* kWgcSmoothnessBufferEnabled = "true";
inline constexpr const char* kWgcSmoothnessBufferMaxMs = "300";
inline constexpr const char* kWgcSmoothnessBufferMaxMsMin = "0";
inline constexpr const char* kWgcSmoothnessBufferVramBudgetMb = "3000";
inline constexpr const char* kWgcSmoothnessBufferVramBudgetMbMin = "0";
inline constexpr const char* kWgcRetainedYuv = "true";
inline constexpr const char* kWgcRetainedPackedP010 = "true";
// auto, or an explicit floor in milliseconds of at most wgc_smoothness_buffer_max_ms.
inline constexpr const char* kWgcSmoothnessFloorMs = "auto";
inline constexpr const char* kWgcAllowLossyBgra8Pool = "false";

// ---- [Video] ----
inline constexpr const char* kVideoEncoder = "auto";
inline constexpr const char* kVideoFps = "120";
inline constexpr const char* kVideoFpsMin = "1";
inline constexpr const char* kVideoFpsMax = "1000";
inline constexpr const char* kVideoRateControl = "VBR";
inline constexpr const char* kVideoBitrate = "75Mbps";
inline constexpr const char* kVideoMaxBitrate = "150Mbps";
inline constexpr const char* kVideoBufferSize = "";
inline constexpr const char* kVideoKeyframeInterval = "2";
inline constexpr const char* kVideoProfile = "auto";
inline constexpr const char* kVideoBFrames = "0";
inline constexpr const char* kVideoBFramesMin = "0";
inline constexpr const char* kVideoBFramesMax = "4";
inline constexpr const char* kVideoCustomOptions = "";
inline constexpr const char* kVideoCaptureCursor = "true";
inline constexpr const char* kVideoVfr = "false";
inline constexpr const char* kVideoVfrAudioSync = "false";
inline constexpr const char* kVideoBitDepth = "auto";
inline constexpr const char* kVideoColorSpace = "auto";
inline constexpr const char* kVideoColorRange = "auto";
inline constexpr const char* kVideoChromaSubsampling = "auto";
inline constexpr const char* kVideoHdrNominalPeakNits = "1000";
inline constexpr const char* kVideoHdrNominalPeakNitsMin = "100";
inline constexpr const char* kVideoHdrNominalPeakNitsMax = "10000";

// ---- [Output] / [Screenshot] ----
inline constexpr const char* kOutputContainer = "mkv";
inline constexpr const char* kOutputMp4Mode = "hybrid";
inline constexpr const char* kOutputFragmentedMp4 = "";
inline constexpr const char* kOutputDir = "";
inline constexpr const char* kOutputScreenshotDir = "";
inline constexpr const char* kOutputLocalCache = "true";
inline constexpr const char* kOutputLocalCacheDir = "";
inline constexpr const char* kScreenshotColorSpace = "both";
inline constexpr const char* kScreenshotCaptureMethod = "auto";

// ---- [ReplayBuffer] (config_load_misc.cpp LoadReplayBufferSettings) ----
inline constexpr const char* kReplayAutoStart = "false";
inline constexpr const char* kReplayDurationSeconds = "30";
inline constexpr const char* kReplayDurationSecondsMin = "5";
inline constexpr const char* kReplayDurationSecondsMax = "3600";
inline constexpr const char* kReplayStorage = "ram";
inline constexpr const char* kReplayBufferDir = "";
inline constexpr const char* kReplayOutputDir = "";
// auto, or 64..65536 MB. The bound lives in replay_buffer_config.h, so the key stays text.
inline constexpr const char* kReplayMaxMemoryMb = "auto";
// auto, 0, or 256..1048576 MB.
inline constexpr const char* kReplayMaxDiskMb = "auto";
inline constexpr const char* kReplayClearAfterSave = "false";
inline constexpr const char* kReplayResumeAfterRecording = "true";

// ---- [Benchmark] ----
inline constexpr const char* kBenchmarkStartDelaySeconds = "0";
inline constexpr const char* kBenchmarkStartDelaySecondsMin = "0";
inline constexpr const char* kBenchmarkStartDelaySecondsMax = "3600";
inline constexpr const char* kBenchmarkDurationSeconds = "0";
inline constexpr const char* kBenchmarkDurationSecondsMin = "0";
inline constexpr const char* kBenchmarkDurationSecondsMax = "86400";
inline constexpr const char* kBenchmarkOutputDir = "";

// ---- [Streaming] (config_load_streaming.cpp, read only behind enabled) ----
inline constexpr const char* kStreamingEnabled = "false";
inline constexpr const char* kStreamingService = "twitch";
inline constexpr const char* kStreamingUrl = "";
inline constexpr const char* kStreamingServer = "";
inline constexpr const char* kStreamingStreamKey = "";
inline constexpr const char* kStreamingVideoBitrate = "0";
inline constexpr const char* kStreamingVideoBitrateMin = "0";
inline constexpr const char* kStreamingVideoBitrateMax = "100000";
inline constexpr const char* kStreamingAudioBitrate = "0";
inline constexpr const char* kStreamingAudioBitrateMin = "0";
inline constexpr const char* kStreamingAudioBitrateMax = "320";
inline constexpr const char* kStreamingMaxFps = "60";
inline constexpr const char* kStreamingMaxFpsMin = "1";
inline constexpr const char* kStreamingMaxFpsMax = "60";
inline constexpr const char* kStreamingBFrames = "0";
inline constexpr const char* kStreamingBFramesMin = "0";
inline constexpr const char* kStreamingBFramesMax = "2";

// ---- [Hotkeys] ----
inline constexpr const char* kHotkeyStartStop = "F9";
inline constexpr const char* kHotkeyToggleOverlay = "";
inline constexpr const char* kHotkeyScreenshot = "";
inline constexpr const char* kHotkeyAudioOnly = "";
inline constexpr const char* kHotkeyBenchmark = "CTRL+7";
inline constexpr const char* kHotkeySaveReplay = "CTRL+5";
inline constexpr const char* kHotkeyToggleReplay = "CTRL+6";
inline constexpr const char* kHotkeyStream = "";

// ---- [FpsLimiter] (config_load_core.cpp LoadFpsLimiter) ----
inline constexpr const char* kFpsLimiterCaptureSyncEnabled = "false";
inline constexpr const char* kFpsLimiterCaptureSyncMultiplier = "1";
inline constexpr const char* kFpsLimiterCaptureSyncMultiplierMin = "1";
inline constexpr const char* kFpsLimiterCaptureSyncMultiplierMax = "8";
inline constexpr const char* kFpsLimiterCaptureSyncLimiterMode = "auto";
inline constexpr const char* kFpsLimiterGeneralEnabled = "false";
inline constexpr const char* kFpsLimiterGeneralFps = "120";
inline constexpr const char* kFpsLimiterGeneralFpsMin = "0";
inline constexpr const char* kFpsLimiterGeneralFpsMax = "1000";
inline constexpr const char* kFpsLimiterGeneralLimiterMode = "auto";

// ---- [NVENC] (config_load_overlay.cpp LoadVideo) ----
inline constexpr const char* kNvencPreset = "p1";
inline constexpr const char* kNvencTuning = "hq";
inline constexpr const char* kNvencMultipass = "disabled";
inline constexpr const char* kNvencSplitEncode = "0";
inline constexpr const char* kNvencQp = "23";
// The deprecated [NVENC] aq= switch only supplies the default of spatial_aq and temporal_aq, so an
// absent key is the empty text rather than "false".
inline constexpr const char* kNvencAq = "";
inline constexpr const char* kNvencLookahead = "off";
inline constexpr const char* kNvencSpatialAq = "false";
inline constexpr const char* kNvencTemporalAq = "false";
inline constexpr const char* kNvencAqStrength = "8";
inline constexpr const char* kNvencAqStrengthMin = "0";
inline constexpr const char* kNvencAqStrengthMax = "15";
inline constexpr const char* kNvencBRefMode = "disabled";

// ---- [AMF] ----
inline constexpr const char* kAmfUsage = "transcoding";
inline constexpr const char* kAmfPreset = "speed";
inline constexpr const char* kAmfQp = "23";
inline constexpr const char* kAmfQpMin = "0";
inline constexpr const char* kAmfQpMax = "255";
// auto, or 1..42.
inline constexpr const char* kAmfAsyncDepth = "auto";
inline constexpr const char* kAmfPreencode = "false";
inline constexpr const char* kAmfPreanalysis = "auto";
inline constexpr const char* kAmfLookahead = "off";
inline constexpr const char* kAmfSpatialAq = "false";
inline constexpr const char* kAmfTemporalAq = "false";
inline constexpr const char* kAmfAqStrength = "1";
inline constexpr const char* kAmfAqStrengthMin = "0";
inline constexpr const char* kAmfAqStrengthMax = "2";
inline constexpr const char* kAmfHighMotionQualityBoost = "false";
inline constexpr const char* kAmfBRefMode = "auto";
inline constexpr const char* kAmfEnforceHrd = "false";
inline constexpr const char* kAmfFillerData = "false";

// ---- [QuickSync] ----
inline constexpr const char* kQsvPreset = "veryfast";
inline constexpr const char* kQsvQp = "23";
inline constexpr const char* kQsvQpMin = "0";
inline constexpr const char* kQsvQpMax = "255";
// auto, or 1..64.
inline constexpr const char* kQsvAsyncDepth = "auto";
inline constexpr const char* kQsvLowPower = "auto";
inline constexpr const char* kQsvLookahead = "off";
inline constexpr const char* kQsvMbbRc = "auto";
inline constexpr const char* kQsvExtBrc = "auto";
inline constexpr const char* kQsvAdaptiveI = "auto";
inline constexpr const char* kQsvAdaptiveB = "auto";
inline constexpr const char* kQsvLowDelayBrc = "auto";
inline constexpr const char* kQsvScenario = "unknown";

// ---- [MediaFoundation] ----
inline constexpr const char* kMfRateControl = "pc_vbr";
inline constexpr const char* kMfQuality = "80";
inline constexpr const char* kMfQualityMin = "0";
inline constexpr const char* kMfQualityMax = "100";
inline constexpr const char* kMfScenario = "live_streaming";
inline constexpr const char* kMfHwEncoding = "true";
inline constexpr const char* kMfQualityVsSpeed = "-1";
inline constexpr const char* kMfQualityVsSpeedMin = "-1";
inline constexpr const char* kMfQualityVsSpeedMax = "100";
inline constexpr const char* kMfLowLatency = "false";

// ---- [VideoScaling] ----
inline constexpr const char* kScalingEnabled = "false";
inline constexpr const char* kScalingOutputResolution = "native";
inline constexpr const char* kScalingQuality = "normal";
inline constexpr const char* kScalingSharpness = "100";
inline constexpr const char* kScalingSharpnessMin = "0";
inline constexpr const char* kScalingSharpnessMax = "100";
// The deprecated [VideoScaling] filter= spelling rewrites quality and sharpness together; an absent
// key is the empty text.
inline constexpr const char* kScalingFilter = "";

// ---- [Graphics] ----
inline constexpr const char* kGraphicsVsyncMode = "default";
inline constexpr const char* kGraphicsAnisotropicFiltering = "default";
inline constexpr const char* kGraphicsSamplerOverrideMode = "safe";
inline constexpr const char* kGraphicsMipMapping = "default";
inline constexpr const char* kGraphicsMipBias = "default";
inline constexpr const char* kGraphicsMipBiasMode = "strict";
inline constexpr const char* kGraphicsMipBiasMin = "default";
inline constexpr const char* kGraphicsMipBiasMax = "default";
inline constexpr const char* kGraphicsForceMipBiasClamp = "false";
inline constexpr const char* kGraphicsNvLodSpreadFix = "false";
inline constexpr const char* kGraphicsLegacyD3dNativeOverlay = "true";
inline constexpr const char* kGraphicsMsaaSamples = "default";
inline constexpr const char* kGraphicsSharpen = "off";
inline constexpr const char* kGraphicsSharpenContrast = "0.5";
inline constexpr const char* kGraphicsSharpenContrastMin = "0";
inline constexpr const char* kGraphicsSharpenContrastMax = "1";
inline constexpr const char* kGraphicsSharpenAmount = "1";
inline constexpr const char* kGraphicsSharpenAmountMin = "0";
inline constexpr const char* kGraphicsSharpenAmountMax = "1";
inline constexpr const char* kGraphicsSharpenColorSpace = "auto";
inline constexpr const char* kGraphicsDisplayGamma = "default";
inline constexpr const char* kGraphicsGammaSource = "2.2";
inline constexpr const char* kGraphicsKeepColorCalibration = "false";
inline constexpr const char* kGraphicsCpuPrerenderLimit = "-1";
inline constexpr const char* kGraphicsCpuPrerenderLimitMin = "-1";
inline constexpr const char* kGraphicsCpuPrerenderLimitMax = "6";
inline constexpr const char* kGraphicsBackbufferCount = "-1";
inline constexpr const char* kGraphicsBackbufferCountMin = "-1";
inline constexpr const char* kGraphicsBackbufferCountMax = "6";
inline constexpr const char* kGraphicsSgssaa = "false";
inline constexpr const char* kGraphicsDisableAutoMipBias = "false";

// ---- [DLSS] ----
inline constexpr const char* kDlssAutoExposure = "default";
inline constexpr const char* kDlssExposureNormalization = "default";
inline constexpr const char* kDlssPreset = "default";
inline constexpr const char* kDlssSharpening = "default";
inline constexpr const char* kDlssFgFactor = "default";
inline constexpr const char* kDlssFgPreset = "default";
inline constexpr const char* kDlssFgMode = "default";
inline constexpr const char* kDlssFgFixedCount = "default";
inline constexpr const char* kDlssFgDynamicMax = "default";
inline constexpr const char* kDlssFgTargetFps = "default";
inline constexpr const char* kDlssDllPath = "";
inline constexpr const char* kStreamlineUpgrade = "false";
inline constexpr const char* kNgxOta = "default";
inline constexpr const char* kNgxLog = "on";
inline constexpr const char* kDlssDebugOverlay = "default";

// ---- [UE5] (config_load_ue5.cpp) ----
inline constexpr const char* kUe5ForceRayReconstruction = "false";
inline constexpr const char* kUe5RayReconstructionOptimalSettings = "off";
inline constexpr const char* kUe5CustomCvarOverrides = "off";
inline constexpr const char* kUe5DisablePostProcessingEffects = "false";
inline constexpr const char* kUe5TonemapperSharpen = "default";
inline constexpr const char* kUe5InternalFpsLimit = "default";
inline constexpr const char* kUe5InternalAnisotropicFiltering = "default";
inline constexpr const char* kUe5InternalTextureMipBias = "default";
inline constexpr const char* kUe5DisplayGamma = "default";
inline constexpr const char* kUe5DepthOfField = "default";
inline constexpr const char* kUe5DlssSuperResolution = "default";
inline constexpr const char* kUe5DlssSuperResolutionQuality = "default";
inline constexpr const char* kUe5HdrOutput = "default";
inline constexpr const char* kUe5HdrPeakLuminance = "default";
inline constexpr const char* kUe5HdrPaperWhite = "default";
inline constexpr const char* kUe5HdrUiLuminance = "default";
inline constexpr const char* kUe5HdrMinLuminance = "default";
inline constexpr const char* kUe5HdrColorGamut = "default";

// ---- [ThirdParty] (config_load_third_party.cpp LoadThirdParty) ----
inline constexpr const char* kThirdPartyDllPath = "";
inline constexpr const char* kThirdPartyCustomDllPaths = "";

// ---- [Overlay] ----
inline constexpr const char* kOverlayEnabled = "true";
inline constexpr const char* kOverlayCaptureIncludeOverlay = "true";
inline constexpr const char* kOverlayScreenshotIncludeOverlay = "true";
inline constexpr const char* kOverlayCaptureIncludeThirdPartyOverlays = "true";
inline constexpr const char* kOverlayScreenshotIncludeThirdPartyOverlays = "true";
inline constexpr const char* kOverlayPosition = "TopLeft";
inline constexpr const char* kOverlayPadding = "10";
inline constexpr const char* kOverlayPaddingMin = "0";
inline constexpr const char* kOverlayPaddingMax = "4096";
inline constexpr const char* kOverlayShowFps = "true";
inline constexpr const char* kOverlayShowFrametime = "true";
inline constexpr const char* kOverlayFrametimeSource = "display_change";
inline constexpr const char* kOverlayShowCpu = "true";
inline constexpr const char* kOverlayShowGpu = "true";
inline constexpr const char* kOverlayShowRam = "true";
inline constexpr const char* kOverlayShowVram = "true";
inline constexpr const char* kOverlayShowRecording = "true";
inline constexpr const char* kOverlayWarnNotRecording = "false";
inline constexpr const char* kOverlayShowFg = "true";
inline constexpr const char* kOverlayShowSystemLatency = "true";
inline constexpr const char* kOverlayLayout = "hero";
inline constexpr const char* kOverlayFont = "auto";
// auto, or a weight from 100 through 900.
inline constexpr const char* kOverlayFontWeight = "auto";
inline constexpr const char* kOverlayScale = "100";
inline constexpr const char* kOverlayScaleMin = "50";
inline constexpr const char* kOverlayScaleMax = "300";
inline constexpr const char* kOverlayRoundedCorners = "8";
inline constexpr const char* kOverlayRoundedCornersMin = "0";
inline constexpr const char* kOverlayRoundedCornersMax = "1000";
inline constexpr const char* kOverlayTextOutline = "true";
inline constexpr const char* kOverlayTextOutlineThickness = "1.5";
inline constexpr const char* kOverlayTextOutlineThicknessMin = "0";
inline constexpr const char* kOverlayTextOutlineThicknessMax = "32";
inline constexpr const char* kOverlayTextUpdateInterval = "500";
inline constexpr const char* kOverlayTextUpdateIntervalMin = "0";
inline constexpr const char* kOverlayTextUpdateIntervalMax = "60000";
inline constexpr const char* kOverlayBgAlpha = "0.60";
inline constexpr const char* kOverlayBgAlphaMin = "0";
inline constexpr const char* kOverlayBgAlphaMax = "1";
inline constexpr const char* kOverlayHdrPaperWhite = "auto";
// The palette the loader applies when a colour key is absent, as the six RGB digits the key expects.
// auto keeps the overlay's own scheme: one hue per hardware name, values in the text colour, amber from 85% load.
inline constexpr const char* kOverlayBgColor = "000000";
inline constexpr const char* kOverlayFpsColor = "B8FA05";
inline constexpr const char* kOverlayCpuColor = "auto";
inline constexpr const char* kOverlayGpuColor = "auto";
inline constexpr const char* kOverlayRamColor = "auto";
inline constexpr const char* kOverlayVramColor = "auto";
inline constexpr const char* kOverlayFrametimeColor = "B8FA05";
inline constexpr const char* kOverlayTextColor = "FFFFFF";
inline constexpr const char* kOverlayTextOutlineColor = "000000";
inline constexpr const char* kOverlayLoadColorLow = "auto";
inline constexpr const char* kOverlayLoadColorMed = "auto";
inline constexpr const char* kOverlayLoadColorHigh = "auto";

// ---- [HardwareSensors] ----
inline constexpr const char* kSensorsEnabled = "auto";
inline constexpr const char* kSensorsPollIntervalMs = "1000";
inline constexpr const char* kSensorsPollIntervalMsMin = "250";
inline constexpr const char* kSensorsPollIntervalMsMax = "10000";
inline constexpr const char* kSensorsBackend = "auto";
// off, auto, a source (nvml, nvapi, windows, lhm), or one exact LibreHardwareMonitor sensor identifier.
inline constexpr const char* kSensorsSelector = "auto";
// The GPU hotspot and memory temperatures are extras: nothing shows them until they are asked for.
inline constexpr const char* kSensorsExtraSelector = "off";

// ---- [DesktopOverlay] ----
inline constexpr const char* kDesktopOverlayEnabled = "false";
inline constexpr const char* kDesktopOverlaySize = "30";
inline constexpr const char* kDesktopOverlaySizeMin = "10";
inline constexpr const char* kDesktopOverlaySizeMax = "200";
inline constexpr const char* kDesktopOverlayPad = "20";
inline constexpr const char* kDesktopOverlayPadMin = "0";
inline constexpr const char* kDesktopOverlayPadMax = "100";
inline constexpr const char* kDesktopOverlayPos = "0";
inline constexpr const char* kDesktopOverlayPosMin = "0";
inline constexpr const char* kDesktopOverlayPosMax = "3";
inline constexpr const char* kDesktopOverlayMode = "0";
inline constexpr const char* kDesktopOverlayModeMin = "0";
inline constexpr const char* kDesktopOverlayModeMax = "3";
inline constexpr const char* kDesktopOverlayAlwaysRender = "false";
inline constexpr const char* kDesktopOverlayAlwaysRenderOnlyWhenGame = "false";
inline constexpr const char* kDesktopOverlayShowEncoderOverloadWarnings = "true";
inline constexpr const char* kDesktopOverlayCoexistWithInject = "false";
inline constexpr const char* kDesktopOverlayForegroundAcquireGraceMs = "2000";
inline constexpr const char* kDesktopOverlayForegroundAcquireGraceMsMin = "0";
inline constexpr const char* kDesktopOverlayForegroundAcquireGraceMsMax = "10000";
inline constexpr const char* kDesktopOverlayProcessList = "";
inline constexpr const char* kWindowHeartbeatEnabled = "false";

// ---- [FaceCamera] (config_load_face_camera.cpp) ----
inline constexpr const char* kFaceCameraEnabled = "false";
inline constexpr const char* kFaceCameraDevice = "default";
// auto, or a WxH request.
inline constexpr const char* kFaceCameraResolution = "1280x720";
inline constexpr const char* kFaceCameraFps = "30";
inline constexpr const char* kFaceCameraFpsMin = "1";
inline constexpr const char* kFaceCameraFpsMax = "240";
inline constexpr const char* kFaceCameraPosition = "bottom_right";
inline constexpr const char* kFaceCameraShape = "rounded";
inline constexpr const char* kFaceCameraCrop = "fill";
inline constexpr const char* kFaceCameraWidthPercent = "24";
inline constexpr const char* kFaceCameraWidthPercentMin = "5";
inline constexpr const char* kFaceCameraWidthPercentMax = "100";
inline constexpr const char* kFaceCameraMarginPercent = "2";
inline constexpr const char* kFaceCameraMarginPercentMin = "0";
inline constexpr const char* kFaceCameraMarginPercentMax = "25";
inline constexpr const char* kFaceCameraXPercent = "100";
inline constexpr const char* kFaceCameraYPercent = "100";
inline constexpr const char* kFaceCameraPercentMin = "0";
inline constexpr const char* kFaceCameraPercentMax = "100";
inline constexpr const char* kFaceCameraCornerRadiusPercent = "12";
inline constexpr const char* kFaceCameraCornerRadiusPercentMax = "50";
inline constexpr const char* kFaceCameraOpacityPercent = "100";
inline constexpr const char* kFaceCameraBorderWidthPercent = "0.75";
inline constexpr const char* kFaceCameraBorderWidthPercentMin = "0";
inline constexpr const char* kFaceCameraBorderWidthPercentMax = "10";
inline constexpr const char* kFaceCameraBorderColor = "#FFFFFF";
inline constexpr const char* kFaceCameraMirror = "true";
inline constexpr const char* kFaceCameraStaleTimeoutMs = "2000";
inline constexpr const char* kFaceCameraStaleTimeoutMsMin = "0";
inline constexpr const char* kFaceCameraStaleTimeoutMsMax = "10000";

// ---- [Audio] / [SystemAudio] / [Microphone] shared encoding defaults ----
// [Audio] is the legacy spelling of the [SystemAudio] source; every one of its keys is an alias.
inline constexpr const char* kAudioSystemEnabled = "true";
inline constexpr const char* kAudioMicrophoneEnabled = "false";
// A numbered source is only read when its enabled key carries a value, so its absent state is the
// empty text: that is the one spelling that reproduces "this section is not configured".
inline constexpr const char* kAudioNumberedEnabled = "";
inline constexpr const char* kAudioDevice = "";
inline constexpr const char* kAudioSystemTrack = "1";
inline constexpr const char* kAudioMicrophoneTrack = "2";
inline constexpr const char* kAudioCodec = "aac";
inline constexpr const char* kAudioBitrate = "320";
// default (48000 Hz), or any positive rate the device can run.
inline constexpr const char* kAudioSampleRate = "default";
inline constexpr const char* kAudioBitDepth = "default";
inline constexpr const char* kAudioDownmix = "false";
inline constexpr const char* kAudioCaptureLatencyMs = "0";

// ---- [AppAudio.N] ----
inline constexpr const char* kAppAudioProcess = "";
inline constexpr const char* kAppAudioProcessId = "0";

// ---- [Profile.*] ----
// The legacy [App.*] spelling of the process selector.
inline constexpr const char* kProfileProcess = "";
inline constexpr const char* kProfileWindowTitle = "";
inline constexpr const char* kProfileWindowMatch = "exact";
inline constexpr const char* kProfileDllInjection = "when_needed";
// An absent video_capture means the profile contributes no video target at all; `inherit` is a
// choice a profile has to state (see llm-wiki/configuration.md).
inline constexpr const char* kProfileVideoCapture = "none";
inline constexpr const char* kProfileMonitor = "auto";
inline constexpr const char* kProfileAudioEnabled = "false";
// A profile names a command to start its game, or names none: an absent line and an empty one both mean "no command",
// so the default is the empty text and there is nothing to distinguish.
inline constexpr const char* kProfileLaunch = "";

// ---- [Logging] ----
// A missing log_level parses as trace, which is also what an empty log_level yields.
inline constexpr const char* kLoggingLogLevel = "trace";
inline constexpr const char* kLoggingCrashDumpDir = "";
// The two legacy [General] switches replace the log level entirely once they carry a value, so their absent state
// is the empty text rather than "false" (which would mean log off).
inline constexpr const char* kGeneralDebugLogging = "";
inline constexpr const char* kGeneralPerfMetricsLogging = "";

// ---- [Diagnostics] ----
inline constexpr const char* kDiagnosticsWgcSkipSplitDeviceFlush = "false";
inline constexpr const char* kDiagnosticsDisplayStallTrace = "false";
inline constexpr const char* kDiagnosticsWgcVideoMemoryReservation = "off";
inline constexpr const char* kDiagnosticsOverlayObserverOnly = "false";
inline constexpr const char* kDiagnosticsOverlayObserverPolicyOnly = "false";
inline constexpr const char* kDiagnosticsOverlayObserverStartupPresentOnly = "false";
inline constexpr const char* kDiagnosticsDx12FocusAnalysis = "false";

// ---- [Performance] ----
inline constexpr const char* kPerformanceProcessPriority = "high";
inline constexpr const char* kPerformanceGpuPriority = "7";
inline constexpr const char* kPerformanceGpuPriorityMin = "-7";
inline constexpr const char* kPerformanceGpuPriorityMax = "7";
inline constexpr const char* kPerformanceGpuSchedulingPriority = "auto";
// The canonical spelling is [Overlay] copy_queue_priority; [Performance] remains readable.
inline constexpr const char* kCopyQueuePriority = "normal";

// ---- [AudioSync] ----
inline constexpr const char* kAudioSyncCaptureLatencyMs = "0";
inline constexpr const char* kAudioSyncMicCaptureLatencyMs = "0";
inline constexpr const char* kAudioSyncLatencyAutodetect = "true";
inline constexpr const char* kAudioSyncScreenGrabQueueCompensation = "true";

// ---- [Runtime] ----
inline constexpr const char* kRuntimeIsolatedHelpers = "auto";

// ---- [Injection] (compatibility lists) ----
inline constexpr const char* kInjectionList = "";
// The creator-host scope is the one [Injection] key whose absent state is not empty: AppConfig::startupCreatorHosts
// starts as "auto" and the line-oriented pass only overwrites it when the key is present.
inline constexpr const char* kStartupCreatorHosts = "auto";

// ---- [UI] ----
inline constexpr const char* kUiOpenOnLaunch = "true";
inline constexpr const char* kUiShowConfigKeys = "false";
inline constexpr const char* kUiFirstRunDone = "false";

}  // namespace ce::config::defaults
