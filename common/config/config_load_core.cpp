#include "config_load_internal.h"

void LoadCoreSettings(ConfigReader& reader, AppConfig& config, const std::string& overrideSection) {
    const ConfigSource& source = reader.Source();
    // Logging. The legacy [General] keys are only read when [Logging] log_level is absent, but they
    // stay recognized keys either way.
    source.Declare("General", "log_level");
    source.Declare("General", "debug_logging");
    source.Declare("General", "perf_metrics_logging");
    const std::string canonicalLogLevelRaw = reader.GetStr("Logging", "log_level", kMissingConfigValue);
    const bool hasCanonicalLogLevel = canonicalLogLevelRaw != kMissingConfigValue;
    const std::string logLevelRaw = hasCanonicalLogLevel ? canonicalLogLevelRaw : reader.GetStr("General", "log_level", "");
    config.logLevel = ParseLogLevelString(logLevelRaw, LogLevel::Trace);

    if (!hasCanonicalLogLevel) {
        const std::string debugLoggingRaw = reader.GetStr("General", "debug_logging", "");
        if (!debugLoggingRaw.empty()) {
            config.logLevel = ParseBool(debugLoggingRaw) ? LogLevel::Debug : LogLevel::Off;
        }
        std::string legacyPerfMetricsLogging = reader.GetStr("General", "perf_metrics_logging", "");
        if (!legacyPerfMetricsLogging.empty() && ParseBool(legacyPerfMetricsLogging)) {
            config.logLevel = LogLevel::Trace;
        }
    }
    config.debugLogging = IsDebugLoggingEnabled(config.logLevel);
    constexpr const char* kMissingLiteralValue = "\x1d";
    std::string globalCaptureMethod = ReadLiteralIniValue(source, "Capture", "capture_method", kMissingLiteralValue);
    if (globalCaptureMethod == kMissingLiteralValue)
        globalCaptureMethod = ReadLiteralIniValue(source, "General", "capture_method", "auto");
    // Silent: config.captureMethod below reads the same key and reports a typo once.
    globalCaptureMethod = NormalizeCaptureMethod(globalCaptureMethod, nullptr);
    std::string globalCaptureMonitor = ReadLiteralIniValue(source, "Capture", "monitor", "auto");
    {
        ce::monitor_selection::Selector monitorSelector;
        globalCaptureMonitor = ce::monitor_selection::TryParseSelector(globalCaptureMonitor, monitorSelector)
                                   ? monitorSelector.canonical
                                   : "auto";
    }

    config.captureMethod =
        NormalizeCaptureMethod(reader.GetStrCompat("Capture", "capture_method", "General", "capture_method", "auto"));
    {
        const std::string monitorValue = reader.GetStr("Capture", "monitor", "auto");
        ce::monitor_selection::Selector monitorSelector;
        if (!ce::monitor_selection::TryParseSelector(monitorValue, monitorSelector)) {
            LogInvalidConfigBoundary("Capture", "monitor", monitorValue, "auto");
            config.captureMonitor = "auto";
        } else {
            config.captureMonitor = monitorSelector.canonical;
        }
    }
    config.blackWhenNoFullscreenFocus = reader.GetBool("Capture", "black_when_no_fullscreen_focus", false);
    for (ApplicationProfile& profile : config.applicationProfiles) {
        if (!profile.captureMonitorExplicit)
            profile.captureMonitor = globalCaptureMonitor;
        std::string profileCaptureMethod = globalCaptureMethod;
        std::string profileOverride =
            ReadLiteralIniValue(source, profile.section, "Capture.capture_method", kMissingLiteralValue);
        if (profileOverride == kMissingLiteralValue)
            profileOverride = ReadLiteralIniValue(source, profile.section, "capture_method", kMissingLiteralValue);
        if (profileOverride != kMissingLiteralValue)
            profileCaptureMethod = NormalizeCaptureMethod(profileOverride, profile.section.c_str());

        ApplicationVideoCapture resolved = profile.videoCapture;
        const bool injectedVideoAllowed =
            profile.target.HasProcess() &&
            (profile.legacyInjectionSyntax ? profile.injectionMode == ApplicationInjectionMode::kCapture
                                           : profile.dllInjection != ApplicationDllInjection::kNever);
        if (resolved == ApplicationVideoCapture::kInherit) {
            resolved = CaptureMethodToApplicationMode(profileCaptureMethod);
            if (resolved == ApplicationVideoCapture::kInherit) {
                resolved = injectedVideoAllowed ? ApplicationVideoCapture::kInject : ApplicationVideoCapture::kWgc;
            }
        }

        if (resolved == ApplicationVideoCapture::kInject && !profile.target.HasProcess()) {
            LogApplicationProfileWarning(
                profile.section, "requests injected video but has no process name; this profile has no video route");
            resolved = ApplicationVideoCapture::kNone;
        } else if (resolved == ApplicationVideoCapture::kInject && !injectedVideoAllowed) {
            const char* reason = profile.legacyInjectionSyntax ? "requires injection_mode=capture"
                                                                : "is blocked by dll_injection=never";
            LogApplicationProfileWarning(
                profile.section,
                std::string("requests injected video but ") + reason + "; this profile has no video route");
            resolved = ApplicationVideoCapture::kNone;
        }
        profile.resolvedVideoCapture = resolved;

        if (!profile.legacyInjectionSyntax) {
            if (resolved == ApplicationVideoCapture::kInject &&
                profile.dllInjection != ApplicationDllInjection::kNever) {
                profile.injectionMode = ApplicationInjectionMode::kCapture;
            } else if (profile.dllInjection == ApplicationDllInjection::kAlways) {
                profile.injectionMode = ApplicationInjectionMode::kOverlay;
            } else {
                profile.injectionMode = ApplicationInjectionMode::kNone;
            }
        }

        if (_stricmp(profile.section.c_str(), overrideSection.c_str()) != 0)
            continue;

        if (profile.resolvedVideoCapture == ApplicationVideoCapture::kNone)
            config.captureMethod = "none";
        else if (profile.videoCapture == ApplicationVideoCapture::kInject)
            config.captureMethod = "inject";
        else if (profile.videoCapture == ApplicationVideoCapture::kWgc)
            config.captureMethod = "wgc";
        else if (profile.videoCapture == ApplicationVideoCapture::kDxgiDup)
            config.captureMethod = "dxgi_dup";
    }
    {
        std::string autoFullscreen =
            Trim(reader.GetStrCompat("Capture", "auto_fullscreen_capture", "General", "auto_fullscreen_capture", "dxgi_dup"));
        std::transform(autoFullscreen.begin(), autoFullscreen.end(), autoFullscreen.begin(),
                       [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        config.autoFullscreenPrefersDxgiDup = !(autoFullscreen == "wgc_window" || autoFullscreen == "wgc");
    }
    config.wgcSkipSplitDeviceFlush =
        reader.GetBoolCompat("Diagnostics", "wgc_skip_split_device_flush", "General", "wgc_skip_split_device_flush", false);
    config.displayStallTrace = reader.GetBool("Diagnostics", "display_stall_trace", false);
    config.wgcSameDeviceCapture =
        reader.GetBoolCompat("WGC", "wgc_same_device_capture", "General", "wgc_same_device_capture", true);
    config.wgcActiveDelayUniformCadence = reader.GetBoolCompat(
        "WGC", "wgc_active_delay_uniform_cadence", "General", "wgc_active_delay_uniform_cadence", true);
    config.wgcSmoothnessBufferEnabled = reader.GetBoolCompat(
        "WGC", "wgc_smoothness_buffer_enabled", "General", "wgc_smoothness_buffer_enabled", true);
    config.wgcSmoothnessBufferMaxMs = static_cast<uint32_t>(std::max(
        0, reader.GetIntCompat("WGC", "wgc_smoothness_buffer_max_ms", "General", "wgc_smoothness_buffer_max_ms", 300)));
    config.wgcSmoothnessBufferVramBudgetMb = static_cast<uint32_t>(std::max(
        0, reader.GetIntCompat("WGC", "wgc_smoothness_buffer_vram_budget_mb", "General",
                        "wgc_smoothness_buffer_vram_budget_mb", 3000)));
    config.wgcRetainedYuv = reader.GetBool("WGC", "wgc_retained_yuv", true);
    config.wgcRetainedPackedP010 = reader.GetBool("WGC", "wgc_retained_packed_p010", true);
    config.wgcVideoMemoryReservation = Trim(reader.GetStrCompat(
        "Diagnostics", "wgc_video_memory_reservation", "General", "wgc_video_memory_reservation", "off"));
    std::transform(config.wgcVideoMemoryReservation.begin(), config.wgcVideoMemoryReservation.end(),
                   config.wgcVideoMemoryReservation.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (config.wgcVideoMemoryReservation != "off" && config.wgcVideoMemoryReservation != "mandatory" &&
        config.wgcVideoMemoryReservation != "full") {
        LogInvalidConfigBoundary("Diagnostics", "wgc_video_memory_reservation", config.wgcVideoMemoryReservation,
                                 "off");
        config.wgcVideoMemoryReservation = "off";
    }
    {
        // wgc_smoothness_floor_ms: "auto" (default) -> derive from measured startup delivery jitter;
        // "0" -> disabled (exact prior behavior); "N" -> explicit floor in ms. Robust to case/spacing.
        std::string floorRaw =
            Trim(reader.GetStrCompat("WGC", "wgc_smoothness_floor_ms", "General", "wgc_smoothness_floor_ms", "auto"));
        std::transform(floorRaw.begin(), floorRaw.end(), floorRaw.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (floorRaw.empty() || floorRaw == "auto") {
            config.wgcSmoothnessFloorAuto = true;
            config.wgcSmoothnessFloorMs = 0;
        } else {
            int parsedFloor = 0;
            if (!TryParseInt(floorRaw, parsedFloor) || parsedFloor < 0 ||
                static_cast<uint32_t>(parsedFloor) > config.wgcSmoothnessBufferMaxMs) {
                LogInvalidConfigBoundary("WGC", "wgc_smoothness_floor_ms", floorRaw, "auto");
                config.wgcSmoothnessFloorAuto = true;
                config.wgcSmoothnessFloorMs = 0;
            } else {
                config.wgcSmoothnessFloorAuto = false;
                config.wgcSmoothnessFloorMs = static_cast<uint32_t>(parsedFloor);
            }
        }
    }
    {
        const std::string canonical =
            reader.GetStrCompat("WGC", "wgc_allow_lossy_bgra8_pool", "General", "wgc_allow_lossy_bgra8_pool", "");
        const std::string legacy = reader.GetStrCompat("WGC", "wgc_prefer_compact_10bit_pool", "General",
                                                "wgc_prefer_compact_10bit_pool", "");
        if (!canonical.empty()) {
            config.wgcAllowLossyBgra8Pool = ParseBool(canonical);
            if (!legacy.empty()) {
                ReportConfigDiagnostic(ConfigDiagnosticKind::kNotice, "WGC", "wgc_prefer_compact_10bit_pool",
                                       "both wgc_allow_lossy_bgra8_pool and the deprecated "
                                       "wgc_prefer_compact_10bit_pool are set; using the canonical option");
                LogWarn(
                    "[Config] Both wgc_allow_lossy_bgra8_pool and deprecated "
                    "wgc_prefer_compact_10bit_pool are set; using the canonical option");
            }
        } else if (!legacy.empty()) {
            config.wgcAllowLossyBgra8Pool = ParseBool(legacy);
            ReportConfigDiagnostic(ConfigDiagnosticKind::kNotice, "WGC", "wgc_prefer_compact_10bit_pool",
                                   "deprecated; use wgc_allow_lossy_bgra8_pool instead");
            LogWarn(
                "[Config] wgc_prefer_compact_10bit_pool is deprecated; use "
                "wgc_allow_lossy_bgra8_pool instead");
        }
    }
    config.crashDumpDir = reader.GetStrCompat("Logging", "crash_dump_dir", "General", "crash_dump_dir", "");
    config.audioCaptureLatencyMs = reader.GetFloatCompat("AudioSync", "audio_capture_latency_ms", "General",
                                                  "audio_capture_latency_ms", 0.0f);
    config.micCaptureLatencyMs =
        reader.GetFloatCompat("AudioSync", "mic_capture_latency_ms", "General", "mic_capture_latency_ms", 0.0f);
    config.audioLatencyAutodetect = reader.GetBoolCompat("AudioSync", "audio_latency_autodetect", "General",
                                                  "audio_latency_autodetect", true);
    config.screenGrabQueueCompensation = reader.GetBoolCompat(
        "AudioSync", "screen_grab_queue_compensation", "General", "screen_grab_queue_compensation", true);

    // Runtime: read once at runtime create (DR-45); the helper transport is fixed for the runtime's lifetime.
    // auto leaves the choice to the client (DR-49); the bool spellings force processes or threads.
    {
        std::string isolation = reader.GetStr("Runtime", "isolated_helpers", "auto");
        std::transform(isolation.begin(), isolation.end(), isolation.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (isolation == "auto" || isolation.empty()) {
            config.helperIsolation = HelperIsolation::kAuto;
        } else if (isolation == "true" || isolation == "1" || isolation == "yes" || isolation == "on") {
            config.helperIsolation = HelperIsolation::kOn;
        } else if (isolation == "false" || isolation == "0" || isolation == "no" || isolation == "off") {
            config.helperIsolation = HelperIsolation::kOff;
        } else {
            LogInvalidConfigBoundary("Runtime", "isolated_helpers", isolation, "auto");
            config.helperIsolation = HelperIsolation::kAuto;
        }
    }

    // Performance (Priority Settings)
    config.processPriority =
        NormalizePriorityString(reader.GetStr("Performance", "process_priority", "high"), "above_normal", false);
    config.video.gpuPriority = reader.GetBoundedInt("Performance", "gpu_priority", 7, -7, 7);
    config.gpuSchedulingPriority =
        NormalizePriorityString(reader.GetStr("Performance", "gpu_scheduling_priority", "auto"), "off", true);
    config.copyQueuePriority =
        reader.GetStrCompat("Overlay", "copy_queue_priority", "Performance", "copy_queue_priority", "normal");
    std::transform(config.copyQueuePriority.begin(), config.copyQueuePriority.end(), config.copyQueuePriority.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (config.copyQueuePriority != "low" && config.copyQueuePriority != "normal" &&
        config.copyQueuePriority != "high") {
        LogInvalidConfigBoundary("Overlay", "copy_queue_priority", config.copyQueuePriority, "normal");
        config.copyQueuePriority = "normal";
    }

    // Fence synchronization settings (hardcoded to optimal values)
    // 0=always wait (ensures capture waits for game to finish rendering)
    config.fenceWaitMode = 0;     // Always wait - prevents race conditions
    config.useGameQueue = false;  // Use dedicated COPY queue for capture

}

namespace {

// The DLSS-G driver-settings overrides are the one graphics group a user can
// configure two ways at once, so the summary is unconditional rather than
// debug-gated: it is the only place that says which channel actually won.
void LogDlssFrameGenerationDriverOverrides(const AppConfig& config) {
    const auto& parsed = config.graphics.parsed;
    if (!HasDlssFGDriverOverride(parsed.fgMode, parsed.fgFixedCount, parsed.fgDynamicMax, parsed.fgTargetFps))
        return;

    char targetText[32];
    if (parsed.fgTargetFps == kDlssFGTargetFpsMaxRefresh)
        snprintf(targetText, sizeof(targetText), "max refresh");
    else if (parsed.fgTargetFps == kDlssFGTargetFpsDefault)
        snprintf(targetText, sizeof(targetText), "default");
    else
        snprintf(targetText, sizeof(targetText), "%u fps", static_cast<unsigned>(parsed.fgTargetFps));

    ConfigLogInfo("Config: DLSS FG driver-settings override: mode=%s fixed=%ux dynamicMax=%ux targetRate=%s",
            DlssFGModeName(parsed.fgMode), static_cast<unsigned>(parsed.fgFixedCount),
            static_cast<unsigned>(parsed.fgDynamicMax), targetText);

    if (parsed.fgMode == kDlssFGModeDynamic && NormalizeDLSSFGFactor(parsed.dlssFGFactor) > 0) {
        ConfigLogInfo(
            "Config: dlss_fg_mode=dynamic stands dlss_fg_factor=%dx down - the runtime picks the cadence per "
            "frame and a forced factor would pin it",
            parsed.dlssFGFactor);
    }
    if (parsed.fgFixedCount > 0 && NormalizeDLSSFGFactor(parsed.dlssFGFactor) > 0 &&
        static_cast<int>(parsed.fgFixedCount) != NormalizeDLSSFGFactor(parsed.dlssFGFactor)) {
        ConfigLogInfo(
            "Config: dlss_fg_fixed_count=%ux and dlss_fg_factor=%dx disagree; they travel different channels "
            "(driver settings vs NGX parameters) and the runtime sees both",
            static_cast<unsigned>(parsed.fgFixedCount), parsed.dlssFGFactor);
    }
}

}  // namespace

void LoadGraphicsSettings(ConfigReader& reader, AppConfig& config) {
    // Graphics Overrides
    config.graphics.vsyncMode = reader.GetStr("Graphics", "vsync_mode", "default");
    config.graphics.anisotropicFiltering = reader.GetStr("Graphics", "anisotropic_filtering", "default");
    config.graphics.samplerOverrideMode = reader.GetStr("Graphics", "sampler_override_mode", "safe");
    std::transform(config.graphics.samplerOverrideMode.begin(), config.graphics.samplerOverrideMode.end(),
                   config.graphics.samplerOverrideMode.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (config.graphics.samplerOverrideMode != "safe" && config.graphics.samplerOverrideMode != "aggressive") {
        config.graphics.samplerOverrideMode = "safe";
    }
    config.graphics.mipMapping = reader.GetStr("Graphics", "mip_mapping", "default");
    std::transform(config.graphics.mipMapping.begin(), config.graphics.mipMapping.end(),
                   config.graphics.mipMapping.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    ce::mip_mapping::Mode mipMappingMode = ce::mip_mapping::Mode::Default;
    if (!ce::mip_mapping::TryParseMode(config.graphics.mipMapping, mipMappingMode)) {
        LogInvalidConfigBoundary("Graphics", "mip_mapping", config.graphics.mipMapping, "default");
        config.graphics.mipMapping = "default";
    }
    config.graphics.mipBias = reader.GetStr("Graphics", "mip_bias", "default");
    if (!config.graphics.mipBias.empty() && config.graphics.mipBias != "default") {
        float parsedMipBias = 0.0f;
        if (!ce::TryParseFiniteFloat(config.graphics.mipBias, parsedMipBias)) {
            LogInvalidConfigBoundary("Graphics", "mip_bias", config.graphics.mipBias, "default");
            config.graphics.mipBias = "default";
        }
    }
    config.graphics.mipBiasMode = reader.GetStr("Graphics", "mip_bias_mode", "strict");
    config.graphics.mipBiasMin = reader.GetStr("Graphics", "mip_bias_min", "default");
    config.graphics.mipBiasMax = reader.GetStr("Graphics", "mip_bias_max", "default");
    {
        float minBias = 0.0f;
        float maxBias = 0.0f;
        const bool hasMin = ce::mip_bias::TryParseLimit(config.graphics.mipBiasMin, minBias);
        const bool hasMax = ce::mip_bias::TryParseLimit(config.graphics.mipBiasMax, maxBias);
        if (!hasMin && !ce::mip_bias::IsUnsetLimitText(config.graphics.mipBiasMin)) {
            LogInvalidConfigBoundary("Graphics", "mip_bias_min", config.graphics.mipBiasMin, "default");
            config.graphics.mipBiasMin = "default";
        }
        if (!hasMax && !ce::mip_bias::IsUnsetLimitText(config.graphics.mipBiasMax)) {
            LogInvalidConfigBoundary("Graphics", "mip_bias_max", config.graphics.mipBiasMax, "default");
            config.graphics.mipBiasMax = "default";
        }
        if (hasMin && hasMax && minBias > maxBias) {
            // No bias satisfies both, and picking one bound would be a guess.
            LogInvalidConfigBoundary("Graphics", "mip_bias_min",
                                     config.graphics.mipBiasMin + " (above mip_bias_max " +
                                         config.graphics.mipBiasMax + ")",
                                     "default");
            config.graphics.mipBiasMin = "default";
            config.graphics.mipBiasMax = "default";
        }
    }
    config.graphics.forceMipBiasClamp = reader.GetBool("Graphics", "force_mip_bias_clamp", false);
    config.graphics.nvLodSpreadFix = reader.GetBool("Graphics", "nv_lod_spread_fix", false);
    config.graphics.legacyD3DNativeOverlay = reader.GetBool("Graphics", "legacy_d3d_native_overlay", true);
    config.graphics.msaaSamples = reader.GetStr("Graphics", "msaa_samples", "default");
    // An unrecognized sharpen mode is "off" rather than a different effect, and
    // the policy header owns that vocabulary so the hook and the host can never
    // disagree about what a value means.
    config.graphics.sharpenMode = reader.GetStr("Graphics", "sharpen", "off");
    if (ce::sharpen::ParseMode(config.graphics.sharpenMode.c_str()) == ce::sharpen::Mode::Off &&
        config.graphics.sharpenMode != "off") {
        LogInvalidConfigBoundary("Graphics", "sharpen", config.graphics.sharpenMode, "off");
        config.graphics.sharpenMode = "off";
    }
    config.graphics.sharpenStrength =
        reader.GetFloatCompat("Graphics", "sharpen_contrast", "Graphics", "sharpen_strength",
                              ce::sharpen::kDefaultStrength);
    if (!std::isfinite(config.graphics.sharpenStrength) ||
        config.graphics.sharpenStrength < ce::sharpen::kMinStrength ||
        config.graphics.sharpenStrength > ce::sharpen::kMaxStrength) {
        LogInvalidConfigBoundary("Graphics", "sharpen_contrast", std::to_string(config.graphics.sharpenStrength),
                                 std::to_string(ce::sharpen::kDefaultStrength));
        config.graphics.sharpenStrength = ce::sharpen::kDefaultStrength;
    }
    config.graphics.sharpenIntensity =
        reader.GetFloatCompat("Graphics", "sharpen_amount", "Graphics", "sharpen_intensity",
                              ce::sharpen::kDefaultIntensity);
    if (!std::isfinite(config.graphics.sharpenIntensity) ||
        config.graphics.sharpenIntensity < ce::sharpen::kMinIntensity ||
        config.graphics.sharpenIntensity > ce::sharpen::kMaxIntensity) {
        LogInvalidConfigBoundary("Graphics", "sharpen_amount", std::to_string(config.graphics.sharpenIntensity),
                                 std::to_string(ce::sharpen::kDefaultIntensity));
        config.graphics.sharpenIntensity = ce::sharpen::kDefaultIntensity;
    }
    config.graphics.sharpenColorSpace = reader.GetStr("Graphics", "sharpen_color_space", "auto");
    if (ce::sharpen::ParseConfiguredSpace(config.graphics.sharpenColorSpace.c_str()) ==
            ce::sharpen::ConfiguredSpace::Auto &&
        config.graphics.sharpenColorSpace != "auto") {
        LogInvalidConfigBoundary("Graphics", "sharpen_color_space", config.graphics.sharpenColorSpace, "auto");
        config.graphics.sharpenColorSpace = "auto";
    }
    auto loadGammaCurve = [&](const char* key, const char* fallback, bool source) {
        const std::string value = reader.GetStr("Graphics", key, fallback);
        ce::gamma::Curve curve = ce::gamma::Curve::Default;
        if (!ce::gamma::TryParse(value.c_str(), curve) || (source && curve == ce::gamma::Curve::Default)) {
            LogInvalidConfigBoundary("Graphics", key, value, fallback);
            return std::string(fallback);
        }
        return std::string(ce::gamma::Name(curve));
    };
    config.graphics.postProcessDisplayGamma = loadGammaCurve("display_gamma", "default", false);
    config.graphics.postProcessGammaSource = loadGammaCurve("gamma_source", "2.2", true);
    config.graphics.keepColorCalibration = reader.GetBool("Graphics", "keep_color_calibration", false);
    config.graphics.cpuPrerenderLimit = reader.GetFloat("Graphics", "cpu_prerender_limit", -1.0f);
    if (!std::isfinite(config.graphics.cpuPrerenderLimit) ||
        config.graphics.cpuPrerenderLimit != std::trunc(config.graphics.cpuPrerenderLimit) ||
        (config.graphics.cpuPrerenderLimit != -1.0f &&
         (config.graphics.cpuPrerenderLimit < 0.0f || config.graphics.cpuPrerenderLimit > 6.0f))) {
        config.graphics.cpuPrerenderLimit = -1.0f;
    }
    config.graphics.backbufferCount = reader.GetInt("Graphics", "backbuffer_count", -1);
    if (config.graphics.backbufferCount != -1 &&
        (config.graphics.backbufferCount < 2 || config.graphics.backbufferCount > 6)) {
        LogInvalidConfigBoundary("Graphics", "backbuffer_count", std::to_string(config.graphics.backbufferCount), "-1");
        config.graphics.backbufferCount = -1;
    }
    config.graphics.sgssaa = reader.GetBool("Graphics", "sgssaa", false);
    config.graphics.disableAutoMipBias = reader.GetBool("Graphics", "disable_auto_mip_bias", false);
    config.graphics.dlssAutoExposure =
        reader.GetStrCompat("DLSS", "dlss_auto_exposure", "Graphics", "dlss_auto_exposure", "default");
    config.graphics.dlssExposureNormalization = reader.GetStrCompat(
        "DLSS", "dlss_exposure_normalization", "Graphics", "dlss_exposure_normalization", "default");
    // The [UE5] section is its own unit: it is a self-contained group of
    // process-local engine CVar overrides with its own value vocabulary.
    LoadUE5Settings(reader, config);

    // DLSS Presets
    config.graphics.dlssPresetDLAA =
        reader.GetStrCompat("DLSS", "dlss_preset_dlaa", "Graphics", "dlss_preset_dlaa", "default");
    config.graphics.dlssPresetQuality =
        reader.GetStrCompat("DLSS", "dlss_preset_quality", "Graphics", "dlss_preset_quality", "default");
    config.graphics.dlssPresetBalanced =
        reader.GetStrCompat("DLSS", "dlss_preset_balanced", "Graphics", "dlss_preset_balanced", "default");
    config.graphics.dlssPresetPerformance =
        reader.GetStrCompat("DLSS", "dlss_preset_performance", "Graphics", "dlss_preset_performance", "default");
    config.graphics.dlssPresetUltraPerformance = reader.GetStrCompat(
        "DLSS", "dlss_preset_ultra_performance", "Graphics", "dlss_preset_ultra_performance", "default");
    config.graphics.dlssPresetUltraQuality = reader.GetStrCompat(
        "DLSS", "dlss_preset_ultra_quality", "Graphics", "dlss_preset_ultra_quality", "default");
    config.graphics.dlssSRPreset =
        reader.GetStrCompat("DLSS", "dlss_sr_preset", "Graphics", "dlss_sr_preset", "default");

    // RR Presets
    config.graphics.dlssRRPresetDLAA =
        reader.GetStrCompat("DLSS", "dlss_rr_preset_dlaa", "Graphics", "dlss_rr_preset_dlaa", "default");
    config.graphics.dlssRRPresetQuality =
        reader.GetStrCompat("DLSS", "dlss_rr_preset_quality", "Graphics", "dlss_rr_preset_quality", "default");
    config.graphics.dlssRRPresetBalanced =
        reader.GetStrCompat("DLSS", "dlss_rr_preset_balanced", "Graphics", "dlss_rr_preset_balanced", "default");
    config.graphics.dlssRRPresetPerformance = reader.GetStrCompat(
        "DLSS", "dlss_rr_preset_performance", "Graphics", "dlss_rr_preset_performance", "default");
    config.graphics.dlssRRPresetUltraPerformance = reader.GetStrCompat(
        "DLSS", "dlss_rr_preset_ultra_performance", "Graphics", "dlss_rr_preset_ultra_performance", "default");
    config.graphics.dlssRRPresetUltraQuality = reader.GetStrCompat(
        "DLSS", "dlss_rr_preset_ultra_quality", "Graphics", "dlss_rr_preset_ultra_quality", "default");
    config.graphics.dlssRRPreset =
        reader.GetStrCompat("DLSS", "dlss_rr_preset", "Graphics", "dlss_rr_preset", "default");
    config.graphics.dlssSharpening =
        reader.GetStrCompat("DLSS", "dlss_sharpening", "Graphics", "dlss_sharpening", "default");
    config.graphics.dlssFgFactor =
        reader.GetStrCompat("DLSS", "dlss_fg_factor", "Graphics", "dlss_fg_factor", "default");
    config.graphics.dlssFgPreset =
        reader.GetStrCompat("DLSS", "dlss_fg_preset", "Graphics", "dlss_fg_preset", "default");
    config.graphics.dlssFgMode = reader.GetStrCompat("DLSS", "dlss_fg_mode", "Graphics", "dlss_fg_mode", "default");
    config.graphics.dlssFgFixedCount =
        reader.GetStrCompat("DLSS", "dlss_fg_fixed_count", "Graphics", "dlss_fg_fixed_count", "default");
    config.graphics.dlssFgDynamicMax =
        reader.GetStrCompat("DLSS", "dlss_fg_dynamic_max", "Graphics", "dlss_fg_dynamic_max", "default");
    config.graphics.dlssFgTargetFps =
        reader.GetStrCompat("DLSS", "dlss_fg_target_fps", "Graphics", "dlss_fg_target_fps", "default");
    // DLL Overrides
    config.graphics.dlssSrDllPath = reader.GetStrCompat("DLSS", "dlss_sr_dll_path", "Graphics", "dlss_sr_dll_path", "");
    config.graphics.dlssRrDllPath = reader.GetStrCompat("DLSS", "dlss_rr_dll_path", "Graphics", "dlss_rr_dll_path", "");
    config.graphics.dlssFgDllPath = reader.GetStrCompat("DLSS", "dlss_fg_dll_path", "Graphics", "dlss_fg_dll_path", "");
    config.graphics.streamlineDllPath =
        reader.GetStrCompat("DLSS", "streamline_dll_path", "Graphics", "streamline_dll_path", "");
    config.graphics.streamlineUpgrade =
        reader.GetBoolCompat("DLSS", "streamline_upgrade", "Graphics", "streamline_upgrade", false);

    config.graphics.ngxOta = reader.GetStrCompat("DLSS", "ngx_ota", "Graphics", "ngx_ota", "default");
    config.graphics.ngxLog = reader.GetStrCompat("DLSS", "ngx_log", "Graphics", "ngx_log", "on");

    config.graphics.dlssDebugOverlay =
        reader.GetStrCompat("DLSS", "dlss_debug_overlay", "Graphics", "dlss_debug_overlay", "default");

    // Fill parsed versions for efficiency
    config.graphics.parsed.presetDLAA = ParseDlssPreset(config.graphics.dlssPresetDLAA);
    config.graphics.parsed.presetQuality = ParseDlssPreset(config.graphics.dlssPresetQuality);
    config.graphics.parsed.presetBalanced = ParseDlssPreset(config.graphics.dlssPresetBalanced);
    config.graphics.parsed.presetPerformance = ParseDlssPreset(config.graphics.dlssPresetPerformance);
    config.graphics.parsed.presetUltraPerformance = ParseDlssPreset(config.graphics.dlssPresetUltraPerformance);
    config.graphics.parsed.presetUltraQuality = ParseDlssPreset(config.graphics.dlssPresetUltraQuality);
    config.graphics.parsed.srPreset = ParseDlssPreset(config.graphics.dlssSRPreset);

    config.graphics.parsed.rrPresetDLAA = ParseDlssRRPreset(config.graphics.dlssRRPresetDLAA);
    config.graphics.parsed.rrPresetQuality = ParseDlssRRPreset(config.graphics.dlssRRPresetQuality);
    config.graphics.parsed.rrPresetBalanced = ParseDlssRRPreset(config.graphics.dlssRRPresetBalanced);
    config.graphics.parsed.rrPresetPerformance = ParseDlssRRPreset(config.graphics.dlssRRPresetPerformance);
    config.graphics.parsed.rrPresetUltraPerformance = ParseDlssRRPreset(config.graphics.dlssRRPresetUltraPerformance);
    config.graphics.parsed.rrPresetUltraQuality = ParseDlssRRPreset(config.graphics.dlssRRPresetUltraQuality);
    config.graphics.parsed.rrPreset = ParseDlssRRPreset(config.graphics.dlssRRPreset);

    config.graphics.parsed.dlssSharpening = ParseDlssSharpening(config.graphics.dlssSharpening);
    config.graphics.parsed.dlssFGFactor = ParseDlssFGFactor(config.graphics.dlssFgFactor);
    config.graphics.parsed.fgPreset = ParseDlssFGPreset(config.graphics.dlssFgPreset);
    config.graphics.parsed.fgMode = ParseDlssFGMode(config.graphics.dlssFgMode);
    config.graphics.parsed.fgFixedCount = ParseDlssFGCount(config.graphics.dlssFgFixedCount);
    config.graphics.parsed.fgDynamicMax = ParseDlssFGCount(config.graphics.dlssFgDynamicMax);
    config.graphics.parsed.fgTargetFps = ParseDlssFGTargetFps(config.graphics.dlssFgTargetFps);

    // Log parsed presets for debugging
    if (IsDebugLoggingEnabled(config.logLevel)) {
        ConfigLogInfo("Config: Parsed dlss_sr_preset='%s' -> ID %u", config.graphics.dlssSRPreset.c_str(),
                config.graphics.parsed.srPreset);
        if (config.graphics.parsed.srPreset > 0) {
            ConfigLogInfo("Config: Global SR Preset Override Active: '%c'",
                    (config.graphics.parsed.srPreset <= 26) ? ('A' + config.graphics.parsed.srPreset - 1) : '?');
        }
        if (config.graphics.parsed.fgPreset > 0) {
            ConfigLogInfo("Config: Frame Generation Preset Override Active: '%c' (ID %u)",
                    (config.graphics.parsed.fgPreset <= 26) ? ('A' + config.graphics.parsed.fgPreset - 1) : '?',
                    config.graphics.parsed.fgPreset);
        }
    }

    LogDlssFrameGenerationDriverOverrides(config);

}

void LoadFpsLimiter(ConfigReader& reader, AppConfig& config) {
    // FPS Limiter
    config.fpsLimiter.captureSyncEnabled = reader.GetBool("FpsLimiter", "capture_sync_enabled", false);
    config.fpsLimiter.captureSyncMultiplier = reader.GetBoundedInt("FpsLimiter", "capture_sync_multiplier", 1, 1, 8);
    config.fpsLimiter.captureSyncLimiterMode =
        ParseLimiterMode(reader.GetStr("FpsLimiter", "capture_sync_limiter_mode", "auto"),
                         "capture_sync_limiter_mode");
    config.fpsLimiter.generalFps = reader.GetBoundedInt("FpsLimiter", "general_fps", 120, 0, 1000);
    // A limit of 0 is no limit, whatever the switch says.
    config.fpsLimiter.generalEnabled =
        reader.GetBool("FpsLimiter", "general_enabled", false) && config.fpsLimiter.generalFps > 0;
    config.fpsLimiter.generalLimiterMode =
        ParseLimiterMode(reader.GetStr("FpsLimiter", "general_limiter_mode", "auto"), "general_limiter_mode");

}
