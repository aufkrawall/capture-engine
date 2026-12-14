#include "test_config_shared.h"

TEST_F(ConfigTest, ParseNumberedSystemAudioSections) {
    WriteConfig(
        "[Audio]\n"
        "codec=opus\n"
        "bitrate=256\n"
        "[SystemAudio.1]\n"
        "enabled=true\n"
        "device=Speakers\n"
        "track=11\n"
        "codec=flac\n"
        "bitrate=999\n"
        "sample_rate=48000\n"
        "bit_depth=24\n"
        "downmix=true\n"
        "[SystemAudio.2]\n"
        "enabled=true\n"
        "device=Headphones\n"
        "track=12,13\n");

    AppConfig config;
    LoadConfig(tempConfigFile, config);

    ASSERT_EQ(config.audioSources.size(), 2u);
    EXPECT_EQ(config.audioSources[0].device, "Speakers");
    EXPECT_EQ(config.audioSources[0].tracks, (std::vector<int>{11}));
    EXPECT_EQ(config.audioSources[1].device, "Headphones");
    EXPECT_EQ(config.audioSources[1].tracks, (std::vector<int>{12, 13}));
    EXPECT_EQ(config.audioSources[0].codec, "flac");
    EXPECT_EQ(config.audioSources[0].bitrate, 999);
    EXPECT_EQ(config.audioSources[0].sampleRate, "48000");
    EXPECT_EQ(config.audioSources[0].bitDepth, "24");
    EXPECT_TRUE(config.audioSources[0].downmix);
    EXPECT_EQ(config.audioSources[1].codec, "opus");
    EXPECT_EQ(config.audioSources[1].bitrate, 256);
}

TEST_F(ConfigTest, ParseNumberedMicrophoneSections) {
    std::string iniContent =
        "[Audio]\n"
        "enabled=true\n"
        "codec=opus\n"
        "\n"
        "[Microphone.1]\n"
        "enabled=true\n"
        "device=Blue Yeti\n"
        "track=21\n";

    WriteConfig(iniContent);

    AppConfig config;
    LoadConfig(tempConfigFile, config);

    bool foundMic = false;
    for (const auto& src : config.audioSources) {
        if (src.sourceType == AudioConfig::Microphone) {
            foundMic = true;
            EXPECT_EQ(src.device, "Blue Yeti");
            EXPECT_TRUE(!src.tracks.empty() && src.tracks[0] == 21);
            EXPECT_EQ(src.codec, "opus");
        }
    }
    EXPECT_TRUE(foundMic);
}

TEST_F(ConfigTest, ParseSuppressLegacyWhenNumbered) {
    std::string iniContent =
        "[Audio.1]\n"
        "enabled=true\n"
        "device=Speakers\n"
        "track=11\n";

    WriteConfig(iniContent);

    AppConfig config;
    LoadConfig(tempConfigFile, config);

    // Should have: [Audio.1] only (no legacy [Audio], no mic)
    size_t sysCount = 0;
    for (const auto& src : config.audioSources) {
        if (src.sourceType == AudioConfig::SystemAudio)
            sysCount++;
    }
    EXPECT_EQ(sysCount, 1);

    // Verify the single source is the numbered one, not legacy
    for (const auto& src : config.audioSources) {
        if (src.sourceType == AudioConfig::SystemAudio) {
            EXPECT_EQ(src.device, "Speakers");
            EXPECT_TRUE(!src.tracks.empty() && src.tracks[0] == 11);
        }
    }
}

TEST_F(ConfigTest, ParseLegacyWhenNumberedWithExplicitEnabled) {
    std::string iniContent =
        "[Audio]\n"
        "enabled=true\n"
        "\n"
        "[Audio.1]\n"
        "enabled=true\n"
        "device=Speakers\n"
        "track=11\n";

    WriteConfig(iniContent);

    AppConfig config;
    LoadConfig(tempConfigFile, config);

    // Should have: [Audio] (default) + [Audio.1], no mic
    size_t sysCount = 0;
    for (const auto& src : config.audioSources) {
        if (src.sourceType == AudioConfig::SystemAudio)
            sysCount++;
    }
    EXPECT_EQ(sysCount, 2);
}

TEST_F(ConfigTest, ParseNumberedDisabled) {
    std::string iniContent =
        "[Audio]\n"
        "enabled=true\n"
        "\n"
        "[Audio.1]\n"
        "enabled=false\n"
        "device=Speakers\n";

    WriteConfig(iniContent);

    AppConfig config;
    LoadConfig(tempConfigFile, config);

    // Should have only [Audio] and disabled mic — [Audio.1] is not added
    bool foundAudio1 = false;
    for (const auto& src : config.audioSources) {
        if (src.sourceType == AudioConfig::SystemAudio && !src.device.empty()) {
            foundAudio1 = true;
        }
    }
    EXPECT_FALSE(foundAudio1);
}

TEST_F(ConfigTest, ParseNumberedEmptySection) {
    std::string iniContent =
        "[Audio]\n"
        "enabled=true\n"
        "\n"
        "[Audio.1]\n"
        // No keys at all — GetStr returns empty, section is skipped
        "\n"
        "[Audio.2]\n"
        "enabled=true\n"
        "device=Headphones\n"
        "track=12\n";

    WriteConfig(iniContent);

    AppConfig config;
    LoadConfig(tempConfigFile, config);

    // Should have: [Audio] + [Audio.2] (Audio.1 has no keys, skipped)
    size_t sysCount = 0;
    for (const auto& src : config.audioSources) {
        if (src.sourceType == AudioConfig::SystemAudio)
            sysCount++;
    }

    // [Audio] (default device="") + [Audio.2] (device=Headphones)
    EXPECT_EQ(sysCount, 2);

    bool foundHeadphones = false;
    for (const auto& src : config.audioSources) {
        if (src.sourceType == AudioConfig::SystemAudio && src.device == "Headphones") {
            foundHeadphones = true;
        }
    }
    EXPECT_TRUE(foundHeadphones);
}

TEST_F(ConfigTest, ParseAudioNumberedInheritsCodec) {
    std::string iniContent =
        "[Audio]\n"
        "enabled=true\n"
        "codec=alac\n"
        "bitrate=192\n"
        "\n"
        "[Audio.1]\n"
        "enabled=true\n"
        "device=Speakers\n";

    WriteConfig(iniContent);

    AppConfig config;
    LoadConfig(tempConfigFile, config);

    // [Audio.1] should inherit codec/bitrate from [Audio]
    for (const auto& src : config.audioSources) {
        if (src.sourceType == AudioConfig::SystemAudio && src.device == "Speakers") {
            EXPECT_EQ(src.codec, "alac");
            EXPECT_EQ(src.bitrate, 192);
        }
    }
}

TEST_F(ConfigTest, AudioDerivedSourcesInheritQualityAndDownmix) {
    std::string iniContent =
        "[Audio]\n"
        "enabled=false\n"
        "codec=flac\n"
        "bitrate=384\n"
        "sample_rate=96000\n"
        "bit_depth=24\n"
        "downmix=true\n"
        "\n"
        "[Audio.1]\n"
        "enabled=true\n"
        "device=Speakers\n"
        "track=11\n"
        "\n"
        "[Microphone]\n"
        "enabled=true\n"
        "device=Mic\n"
        "track=12\n"
        "\n"
        "[Microphone.1]\n"
        "enabled=true\n"
        "device=Mic 2\n"
        "track=13\n"
        "\n"
        "[AppAudio.1]\n"
        "enabled=true\n"
        "process=Game.exe\n"
        "track=14\n";

    WriteConfig(iniContent);

    AppConfig config;
    LoadConfig(tempConfigFile, config);

    bool foundAudio = false;
    bool foundMic = false;
    bool foundMicNumbered = false;
    bool foundApp = false;
    for (const auto& src : config.audioSources) {
        if (src.tracks.empty()) {
            continue;
        }
        if (src.tracks[0] == 11)
            foundAudio = true;
        if (src.tracks[0] == 12)
            foundMic = true;
        if (src.tracks[0] == 13)
            foundMicNumbered = true;
        if (src.tracks[0] == 14)
            foundApp = true;

        EXPECT_EQ(src.codec, "flac");
        EXPECT_EQ(src.bitrate, 384);
        EXPECT_EQ(src.sampleRate, "96000");
        EXPECT_EQ(src.bitDepth, "24");
        EXPECT_TRUE(src.downmix);
    }

    EXPECT_TRUE(foundAudio);
    EXPECT_TRUE(foundMic);
    EXPECT_TRUE(foundMicNumbered);
    EXPECT_TRUE(foundApp);
}

TEST_F(ConfigTest, AppAudioCanOverrideInheritedDownmixAndQuality) {
    std::string iniContent =
        "[Audio]\n"
        "enabled=false\n"
        "codec=alac\n"
        "bitrate=192\n"
        "sample_rate=48000\n"
        "bit_depth=24\n"
        "downmix=true\n"
        "\n"
        "[AppAudio.1]\n"
        "enabled=true\n"
        "process=Game.exe\n"
        "track=3\n"
        "codec=opus\n"
        "bitrate=256\n"
        "sample_rate=44100\n"
        "bit_depth=16\n"
        "downmix=false\n";

    WriteConfig(iniContent);

    AppConfig config;
    LoadConfig(tempConfigFile, config);

    bool foundApp = false;
    for (const auto& src : config.audioSources) {
        if (src.sourceType == AudioConfig::AppAudio) {
            foundApp = true;
            EXPECT_EQ(src.codec, "opus");
            EXPECT_EQ(src.bitrate, 256);
            EXPECT_EQ(src.sampleRate, "44100");
            EXPECT_EQ(src.bitDepth, "16");
            EXPECT_FALSE(src.downmix);
        }
    }
    EXPECT_TRUE(foundApp);
}

// Regression: capture latency is per device-domain. The render endpoint ([General]
// audio_capture_latency_ms) covers the system loopback AND every app process-loopback source,
// but the microphone is a separate input device and must NOT inherit the render-endpoint value
// (it falls back to mic_capture_latency_ms, default 0). Before the device-domain fix the mic
// inherited the loopback value and got wrongly equalized, delaying it ~46 ms.
TEST_F(ConfigTest, CaptureLatencyIsPerDeviceDomain) {
    std::string iniContent =
        "[General]\n"
        "audio_capture_latency_ms=46\n"
        "\n"
        "[Audio]\n"
        "enabled=true\n"
        "device=Speakers\n"
        "track=1\n"
        "\n"
        "[Audio.1]\n"
        "enabled=true\n"
        "device=Speakers2\n"
        "track=11\n"
        "\n"
        "[Microphone]\n"
        "enabled=true\n"
        "device=Mic\n"
        "track=2\n"
        "\n"
        "[Microphone.1]\n"
        "enabled=true\n"
        "device=Mic2\n"
        "track=13\n"
        "\n"
        "[AppAudio.1]\n"
        "enabled=true\n"
        "process=Game.exe\n"
        "track=3\n";

    WriteConfig(iniContent);

    AppConfig config;
    LoadConfig(tempConfigFile, config);

    EXPECT_FLOAT_EQ(config.audioCaptureLatencyMs, 46.0f);
    EXPECT_FLOAT_EQ(config.micCaptureLatencyMs, 0.0f);
    EXPECT_TRUE(config.audioLatencyAutodetect);
    EXPECT_TRUE(config.screenGrabQueueCompensation);

    bool sawSystem = false, sawSystemNumbered = false, sawApp = false, sawMic = false, sawMicNumbered = false;
    for (const auto& src : config.audioSources) {
        if (src.tracks.empty())
            continue;
        switch (src.sourceType) {
            case AudioConfig::SystemAudio:
                // Render-endpoint domain: inherits the [General] value.
                EXPECT_FLOAT_EQ(src.captureLatencyMs, 46.0f)
                    << "system loopback should inherit render-endpoint latency";
                if (src.tracks[0] == 1)
                    sawSystem = true;
                if (src.tracks[0] == 11)
                    sawSystemNumbered = true;
                break;
            case AudioConfig::AppAudio:
                // Same render endpoint: inherits the [General] value.
                EXPECT_FLOAT_EQ(src.captureLatencyMs, 46.0f) << "app process-loopback shares the render endpoint";
                sawApp = true;
                break;
            case AudioConfig::Microphone:
                // Separate input domain: must NOT inherit the render-endpoint value.
                EXPECT_FLOAT_EQ(src.captureLatencyMs, 0.0f) << "microphone must not inherit render-endpoint latency";
                if (src.tracks[0] == 2)
                    sawMic = true;
                if (src.tracks[0] == 13)
                    sawMicNumbered = true;
                break;
        }
    }
    EXPECT_TRUE(sawSystem);
    EXPECT_TRUE(sawSystemNumbered);
    EXPECT_TRUE(sawApp);
    EXPECT_TRUE(sawMic);
    EXPECT_TRUE(sawMicNumbered);
}

// A per-mic capture_latency_ms override and the [General] mic_capture_latency_ms fallback both
// apply to the mic domain independently of the render-endpoint value.
TEST_F(ConfigTest, MicLatencyOverrideAndFallback) {
    std::string iniContent =
        "[General]\n"
        "audio_capture_latency_ms=46\n"
        "mic_capture_latency_ms=5\n"
        "\n"
        "[Microphone]\n"
        "enabled=true\n"
        "device=Mic\n"
        "track=2\n"
        "\n"
        "[Microphone.1]\n"
        "enabled=true\n"
        "device=Mic2\n"
        "track=13\n"
        "capture_latency_ms=8\n";

    WriteConfig(iniContent);

    AppConfig config;
    LoadConfig(tempConfigFile, config);

    EXPECT_FLOAT_EQ(config.micCaptureLatencyMs, 5.0f);
    for (const auto& src : config.audioSources) {
        if (src.sourceType != AudioConfig::Microphone || src.tracks.empty())
            continue;
        if (src.tracks[0] == 2)
            EXPECT_FLOAT_EQ(src.captureLatencyMs, 5.0f);  // [General] mic fallback
        if (src.tracks[0] == 13)
            EXPECT_FLOAT_EQ(src.captureLatencyMs, 8.0f);  // per-mic override
    }
}

TEST_F(WhitelistEntryTest, OverlayWhitelistEntries) {
    std::string iniContent =
        "[Injection]\n"
        "overlay_whitelist=(\n"
        "  overlay.exe:exact\n"
        "  app.exe:App Window:title_executable\n"
        ")\n";

    WriteConfig(iniContent);

    AppConfig config;
    LoadConfig(tempConfigFile, config);

    EXPECT_EQ(config.overlayWhitelist.size(), 2);

    if (config.overlayWhitelist.size() >= 2) {
        EXPECT_EQ(config.overlayWhitelist[0].pattern, "overlay.exe");
        EXPECT_EQ(config.overlayWhitelist[0].windowName, "");
        EXPECT_EQ(config.overlayWhitelist[0].mode, MatchMode::kExact);

        EXPECT_EQ(config.overlayWhitelist[1].pattern, "app.exe");
        EXPECT_EQ(config.overlayWhitelist[1].windowName, "App Window");
        EXPECT_EQ(config.overlayWhitelist[1].mode, MatchMode::kTitleExecutable);
    }
}

TEST_F(ConfigTest, CaptureMethodPredicateFamilies) {
    EXPECT_TRUE(IsDxgiDupCaptureMethod("dxgi_dup"));
    EXPECT_TRUE(IsDxgiDupCaptureMethod("desktop_dup"));
    EXPECT_FALSE(IsDxgiDupCaptureMethod("wgc"));
    EXPECT_FALSE(IsDxgiDupCaptureMethod("inject"));
    EXPECT_FALSE(IsDxgiDupCaptureMethod("auto"));

    // Screen-grab family = any non-inject desktop/window grab method.
    EXPECT_TRUE(IsScreenGrabCaptureMethod("wgc"));
    EXPECT_TRUE(IsScreenGrabCaptureMethod("screengrab"));
    EXPECT_TRUE(IsScreenGrabCaptureMethod("dxgi_dup"));
    EXPECT_TRUE(IsScreenGrabCaptureMethod("desktop_dup"));
    EXPECT_FALSE(IsScreenGrabCaptureMethod("inject"));
    EXPECT_FALSE(IsScreenGrabCaptureMethod("auto"));
    EXPECT_FALSE(IsScreenGrabCaptureMethod("none"));
    EXPECT_TRUE(IsVideoCaptureDisabledMethod("none"));
    EXPECT_FALSE(IsVideoCaptureDisabledMethod("auto"));

    // dxgi_dup must not be mistaken for wgc or auto.
    EXPECT_FALSE(IsWgcCaptureMethod("dxgi_dup"));
    EXPECT_FALSE(IsAutoCaptureMethod("dxgi_dup"));
    EXPECT_FALSE(IsInjectCaptureMethod("dxgi_dup"));
}

TEST_F(ConfigTest, ParseOverlayInclusionOptions) {
    std::string iniContent =
        "[Overlay]\n"
        "enabled=true\n"
        "observer_only=true\n"
        "observer_policy_only=true\n"
        "observer_startup_present_only=true\n"
        "capture_include_overlay=false\n"
        "screenshot_include_overlay=false\n";

    WriteConfig(iniContent);

    AppConfig config;
    LoadConfig(tempConfigFile, config);

    EXPECT_TRUE(config.overlay.showOverlay);
    EXPECT_TRUE(config.overlay.observerOnly);
    EXPECT_TRUE(config.overlay.observerPolicyOnly);
    EXPECT_TRUE(config.overlay.observerStartupPresentOnly);
    EXPECT_FALSE(config.overlay.captureIncludeOverlay);
    EXPECT_FALSE(config.overlay.screenshotIncludeOverlay);
    // dx12_focus_analysis is absent here -> defaults off.
    EXPECT_FALSE(config.overlay.dx12FocusAnalysis);
    EXPECT_FALSE(IsOverlayDx12FocusAnalysis(config.overlay));
}

TEST_F(ConfigTest, ParseOverlayFrameTimeSource) {
    WriteConfig(
        "[Overlay]\n"
        "frametime_source=presentation\n");

    AppConfig config;
    LoadConfig(tempConfigFile, config);
    EXPECT_EQ(config.overlay.frameTimeSource, FrameTimeSource::Presentation);

    WriteConfig(
        "[Overlay]\n"
        "frametime_source=invalid\n");
    LoadConfig(tempConfigFile, config);
    EXPECT_EQ(config.overlay.frameTimeSource, FrameTimeSource::DisplayChange);
}

TEST_F(ConfigTest, ParseOverlaySystemLatencyOption) {
    WriteConfig(
        "[Overlay]\n"
        "show_system_latency=false\n");

    AppConfig config;
    LoadConfig(tempConfigFile, config);
    EXPECT_FALSE(config.overlay.showSystemLatency);

    WriteConfig("[Overlay]\n");
    LoadConfig(tempConfigFile, config);
    EXPECT_TRUE(config.overlay.showSystemLatency);
}

TEST_F(ConfigTest, ParseOverlayWarnNotRecordingOption) {
    WriteConfig(
        "[Overlay]\n"
        "warn_not_recording=true\n");

    AppConfig config;
    LoadConfig(tempConfigFile, config);
    EXPECT_TRUE(config.overlay.warnNotRecording);

    WriteConfig("[Overlay]\n");
    LoadConfig(tempConfigFile, config);
    EXPECT_FALSE(config.overlay.warnNotRecording);
}

TEST_F(ConfigTest, ParseDx12FocusAnalysisOption) {
    WriteConfig(
        "[Overlay]\n"
        "enabled=true\n"
        "dx12_focus_analysis=true\n");

    AppConfig config;
    LoadConfig(tempConfigFile, config);

    EXPECT_TRUE(config.overlay.dx12FocusAnalysis);
    EXPECT_TRUE(IsOverlayDx12FocusAnalysis(config.overlay));
}

TEST_F(ConfigTest, ScreenshotColorSpaceAcceptsEveryDocumentedMode) {
    WriteConfig(
        "[Screenshot]\n"
        "color_space=auto\n");
    AppConfig autoConfig;
    LoadConfig(tempConfigFile, autoConfig);
    EXPECT_EQ(autoConfig.screenshotColorSpace, "auto");

    WriteConfig(
        "[Screenshot]\n"
        "color_space=BOTH\n");
    AppConfig bothConfig;
    LoadConfig(tempConfigFile, bothConfig);
    EXPECT_EQ(bothConfig.screenshotColorSpace, "both");

    // Combined HDR plus SDR publication is the shipped default, so an absent
    // section must not quietly fall back to the HDR-only policy.
    WriteConfig("[Video]\n");
    AppConfig defaultConfig;
    LoadConfig(tempConfigFile, defaultConfig);
    EXPECT_EQ(defaultConfig.screenshotColorSpace, "both");
    EXPECT_EQ(defaultConfig.screenshotCaptureMethod, "auto");
}

TEST_F(ConfigTest, ScreenshotCaptureMethodAcceptsEveryModeAndProfileOverride) {
    WriteConfig(
        "[Screenshot]\n"
        "capture_method=WGC_MONITOR\n"
        "[Profile.WindowGame]\n"
        "process=win.exe\n"
        "Screenshot.capture_method=wgc_window\n"
        "[Profile.HookGame]\n"
        "process=hook.exe\n"
        "Screenshot.capture_method=auto\n"
        "[Profile.InheritGame]\n"
        "process=inherit.exe\n"
        "[Profile.InvalidGame]\n"
        "process=bad.exe\n"
        "Screenshot.capture_method=gdi\n");
    AppConfig config;
    LoadConfig(tempConfigFile, config);
    EXPECT_EQ(config.screenshotCaptureMethod, "wgc_monitor");
    ASSERT_EQ(config.applicationProfiles.size(), 4u);
    EXPECT_EQ(config.applicationProfiles[0].screenshotCaptureMethod, "wgc_window");
    EXPECT_EQ(config.applicationProfiles[1].screenshotCaptureMethod, "auto");
    EXPECT_EQ(config.applicationProfiles[2].screenshotCaptureMethod, "wgc_monitor");
    EXPECT_EQ(config.applicationProfiles[3].screenshotCaptureMethod, "wgc_monitor");

    WriteConfig(
        "[Screenshot]\n"
        "capture_method=invalid\n");
    AppConfig invalidConfig;
    LoadConfig(tempConfigFile, invalidConfig);
    EXPECT_EQ(invalidConfig.screenshotCaptureMethod, "auto");
}

TEST_F(ConfigTest, ParseWgcExperimentalFlags) {
    WriteConfig(
        "[General]\n"
        "wgc_skip_split_device_flush=true\n"
        "wgc_same_device_capture=true\n"
        "wgc_smoothness_buffer_enabled=false\n"
        "wgc_smoothness_buffer_max_ms=125\n"
        "wgc_smoothness_buffer_vram_budget_mb=512\n"
        "wgc_video_memory_reservation=full\n");

    AppConfig config;
    LoadConfig(tempConfigFile, config);

    EXPECT_TRUE(config.wgcSkipSplitDeviceFlush);
    EXPECT_TRUE(config.wgcSameDeviceCapture);
    EXPECT_FALSE(config.wgcSmoothnessBufferEnabled);
    EXPECT_EQ(config.wgcSmoothnessBufferMaxMs, 125u);
    EXPECT_EQ(config.wgcSmoothnessBufferVramBudgetMb, 512u);
    EXPECT_EQ(config.wgcVideoMemoryReservation, "full");
}

TEST_F(ConfigTest, InvalidWgcVideoMemoryReservationStaysDiagnosticOff) {
    WriteConfig("[General]\nwgc_video_memory_reservation=aggressive\n");
    AppConfig config;
    LoadConfig(tempConfigFile, config);
    EXPECT_EQ(config.wgcVideoMemoryReservation, "off");
}

TEST_F(ConfigTest, MissingPerformancePriorityValuesUseShippedDefaults) {
    WriteConfig("[Performance]\n");

    AppConfig config;
    LoadConfig(tempConfigFile, config);

    EXPECT_EQ(config.processPriority, "high");
    EXPECT_EQ(config.video.gpuPriority, 7);
    EXPECT_EQ(config.gpuSchedulingPriority, "auto");
}

TEST_F(ConfigTest, ParseCanonicalWgcLossyPoolOption) {
    WriteConfig("[General]\nwgc_allow_lossy_bgra8_pool=true\n");

    AppConfig config;
    LoadConfig(tempConfigFile, config);

    EXPECT_TRUE(config.wgcAllowLossyBgra8Pool);
}

TEST_F(ConfigTest, DeprecatedCompactPoolAliasIsUsedOnlyWhenCanonicalOptionIsAbsent) {
    WriteConfig("[General]\nwgc_prefer_compact_10bit_pool=true\n");
    AppConfig legacyOnly;
    LoadConfig(tempConfigFile, legacyOnly);
    EXPECT_TRUE(legacyOnly.wgcAllowLossyBgra8Pool);

    WriteConfig(
        "[General]\n"
        "wgc_prefer_compact_10bit_pool=true\n"
        "wgc_allow_lossy_bgra8_pool=false\n");
    AppConfig canonicalWins;
    LoadConfig(tempConfigFile, canonicalWins);
    EXPECT_FALSE(canonicalWins.wgcAllowLossyBgra8Pool);
}

TEST_F(ConfigTest, LegacyWgcAliasesNormalizeToWgc) {
    const char* aliases[] = {"screengrab", "framegrab"};

    for (const char* alias : aliases) {
        WriteConfig(std::string("[General]\n") + "capture_method=" + alias + "\n");

        AppConfig config;
        LoadConfig(tempConfigFile, config);

        EXPECT_EQ(config.captureMethod, "wgc") << alias;
    }
}

TEST_F(ConfigTest, DxgiDupAliasesNormalizeToDxgiDup) {
    const char* aliases[] = {"dxgi_dup", "desktop_dup", "duplication", "dxgi_duplication", "DXGI_DUP"};

    for (const char* alias : aliases) {
        WriteConfig(std::string("[General]\n") + "capture_method=" + alias + "\n");

        AppConfig config;
        LoadConfig(tempConfigFile, config);

        EXPECT_EQ(config.captureMethod, "dxgi_dup") << alias;
    }
}

TEST_F(ConfigTest, AutoFullscreenCaptureBackendOption) {
    // Default: duplication preferred for unhooked fullscreen games (hardware
    // cursor preservation).
    {
        WriteConfig("[General]\ncapture_method=auto\n");
        AppConfig config;
        LoadConfig(tempConfigFile, config);
        EXPECT_TRUE(config.autoFullscreenPrefersDxgiDup);
    }
    {
        WriteConfig("[General]\nauto_fullscreen_capture=dxgi_dup\n");
        AppConfig config;
        LoadConfig(tempConfigFile, config);
        EXPECT_TRUE(config.autoFullscreenPrefersDxgiDup);
    }
    {
        WriteConfig("[General]\nauto_fullscreen_capture=wgc_window\n");
        AppConfig config;
        LoadConfig(tempConfigFile, config);
        EXPECT_FALSE(config.autoFullscreenPrefersDxgiDup);
    }
    {
        WriteConfig("[General]\nauto_fullscreen_capture=WGC\n");
        AppConfig config;
        LoadConfig(tempConfigFile, config);
        EXPECT_FALSE(config.autoFullscreenPrefersDxgiDup);
    }
    {
        // Unknown values keep the safe default (duplication).
        WriteConfig("[General]\nauto_fullscreen_capture=bogus\n");
        AppConfig config;
        LoadConfig(tempConfigFile, config);
        EXPECT_TRUE(config.autoFullscreenPrefersDxgiDup);
    }
}

TEST_F(ConfigTest, MonitorSelectorParsesAndInvalidValuesFailToAuto) {
    WriteConfig("[Capture]\nmonitor=cursor\n");
    AppConfig config;
    LoadConfig(tempConfigFile, config);
    EXPECT_EQ(config.captureMonitor, "cursor");

    WriteConfig("[Capture]\nmonitor=id:\\\\?\\DISPLAY#ACME123#{monitor-guid}\n");
    LoadConfig(tempConfigFile, config);
    EXPECT_EQ(config.captureMonitor, "id:\\\\?\\DISPLAY#ACME123#{monitor-guid}");

    WriteConfig("[Capture]\nmonitor=id:\n");
    LoadConfig(tempConfigFile, config);
    EXPECT_EQ(config.captureMonitor, "auto");

    WriteConfig("[Capture]\nmonitor=display-2\n");
    LoadConfig(tempConfigFile, config);
    EXPECT_EQ(config.captureMonitor, "auto");
}

TEST_F(ConfigTest, FullscreenFocusBlackoutParsesGloballyAndFromProfile) {
    WriteConfig("[Capture]\nblack_when_no_fullscreen_focus=true\n");
    AppConfig config;
    LoadConfig(tempConfigFile, config);
    EXPECT_TRUE(config.blackWhenNoFullscreenFocus);

    WriteConfig(
        "[Capture]\n"
        "black_when_no_fullscreen_focus=false\n"
        "[Profile.Privacy]\n"
        "process=privacy-game.exe\n"
        "video_capture=dxgi_dup\n"
        "Capture.black_when_no_fullscreen_focus=true\n");
    LoadConfig(tempConfigFile, config, "privacy-game.exe");
    EXPECT_TRUE(config.blackWhenNoFullscreenFocus);
}
