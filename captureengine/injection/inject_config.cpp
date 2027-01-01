#include "inject_config.h"

#include "common/config/config.h"
#include "common/logging/logging.h"
#include "common/platform/ansi_path.h"
#include "common/platform/package_module.h"
#include "common/platform/path_utils.h"
#include "common/capture/reserved_capture_output.h"
#include "injection_path_policy.h"
#include "common/ipc/shared_defs.h"
#include "common/graphics/sharpen_policy.h"
#include "common/graphics/gamma_policy.h"

#include <cstring>
#include <filesystem>
#include <functional>
#include <string>

void UpdateSharedMemoryFromConfig(SharedMemoryLayout* sharedMemory, const AppConfig& config) {
    // The package's folder (captureengine.exe or cengine.dll), also in a client's process.
    const std::string packageDir = ce::ansi_path::ModuleDirectoryAnsi(ce::package::PackageModule());
    UpdateSharedMemoryFromConfig(sharedMemory, config, packageDir);
}

void UpdateSharedMemoryFromConfig(SharedMemoryLayout* sharedMemory, const AppConfig& config,
                                  const std::string& packageDir) {
    if (!sharedMemory)
        return;

    static uint64_t configSummaryHash = 0;

    sharedMemory->SetDebugLogging(IsDebugLoggingEnabled(config.logLevel));
    sharedMemory->SetLogLevel(config.logLevel);
    strncpy(sharedMemory->logFilePath, config.logFilePath.c_str(), sizeof(sharedMemory->logFilePath) - 1);
    sharedMemory->logFilePath[sizeof(sharedMemory->logFilePath) - 1] = '\0';

    sharedMemory->benchmark.startDelaySeconds.store(config.benchmark.startDelaySeconds, std::memory_order_release);
    sharedMemory->benchmark.durationSeconds.store(config.benchmark.durationSeconds, std::memory_order_release);

    std::string resolvedOutputDir = config.benchmark.outputDir;
    if (resolvedOutputDir.find('%') != std::string::npos) {
        // The hook reads this as ANSI text inside the game, so %DOCUMENTS%-style
        // references are resolved here. A folder whose real name the code page
        // cannot express is created now so its ASCII short name can stand in.
        const std::filesystem::path expanded(ce::capture_output::ExpandConfiguredPathReferences(
            std::filesystem::path(resolvedOutputDir).wstring()));
        if (expanded.is_absolute()) {
            std::error_code ignored;
            std::filesystem::create_directories(expanded, ignored);
        }
        resolvedOutputDir = ce::path::AnsiCompatiblePath(expanded.wstring());
    }
    resolvedOutputDir = ce::injection::ResolveBenchmarkOutputDirectory(resolvedOutputDir, packageDir);
    strncpy(sharedMemory->benchmark.outputDir, resolvedOutputDir.c_str(),
            sizeof(sharedMemory->benchmark.outputDir) - 1);
    sharedMemory->benchmark.outputDir[sizeof(sharedMemory->benchmark.outputDir) - 1] = '\0';

    auto& graphics = sharedMemory->graphicsConfig;
    strncpy(graphics.vsyncMode, config.graphics.vsyncMode.c_str(), sizeof(graphics.vsyncMode) - 1);
    graphics.vsyncMode[sizeof(graphics.vsyncMode) - 1] = '\0';
    strncpy(graphics.anisotropicFiltering, config.graphics.anisotropicFiltering.c_str(), sizeof(graphics.anisotropicFiltering) - 1);
    graphics.anisotropicFiltering[sizeof(graphics.anisotropicFiltering) - 1] = '\0';
    strncpy(graphics.samplerOverrideMode, config.graphics.samplerOverrideMode.c_str(),
            sizeof(graphics.samplerOverrideMode) - 1);
    graphics.samplerOverrideMode[sizeof(graphics.samplerOverrideMode) - 1] = '\0';
    strncpy(graphics.mipMapping, config.graphics.mipMapping.c_str(), sizeof(graphics.mipMapping) - 1);
    graphics.mipMapping[sizeof(graphics.mipMapping) - 1] = '\0';
    strncpy(graphics.mipBias, config.graphics.mipBias.c_str(), sizeof(graphics.mipBias) - 1);
    graphics.mipBias[sizeof(graphics.mipBias) - 1] = '\0';
    strncpy(graphics.mipBiasMode, config.graphics.mipBiasMode.c_str(), sizeof(graphics.mipBiasMode) - 1);
    graphics.mipBiasMode[sizeof(graphics.mipBiasMode) - 1] = '\0';
    strncpy(graphics.mipBiasMin, config.graphics.mipBiasMin.c_str(), sizeof(graphics.mipBiasMin) - 1);
    graphics.mipBiasMin[sizeof(graphics.mipBiasMin) - 1] = '\0';
    strncpy(graphics.mipBiasMax, config.graphics.mipBiasMax.c_str(), sizeof(graphics.mipBiasMax) - 1);
    graphics.mipBiasMax[sizeof(graphics.mipBiasMax) - 1] = '\0';
    graphics.forceMipBiasClamp = config.graphics.forceMipBiasClamp;
    strncpy(graphics.msaaSamples, config.graphics.msaaSamples.c_str(), sizeof(graphics.msaaSamples) - 1);
    graphics.msaaSamples[sizeof(graphics.msaaSamples) - 1] = '\0';
    // The vocabulary lives in the policy header, so the host publishes the same
    // parsed enums the hook would resolve rather than a second copy of the rules.
    graphics.sharpenMode = static_cast<uint8_t>(ce::sharpen::ParseMode(config.graphics.sharpenMode.c_str()));
    graphics.sharpenColorSpace =
        static_cast<uint8_t>(ce::sharpen::ParseConfiguredSpace(config.graphics.sharpenColorSpace.c_str()));
    ce::gamma::Curve displayCurve = ce::gamma::Curve::Default;
    ce::gamma::Curve sourceCurve = ce::gamma::Curve::Power22;
    ce::gamma::TryParse(config.graphics.postProcessDisplayGamma.c_str(), displayCurve);
    ce::gamma::TryParse(config.graphics.postProcessGammaSource.c_str(), sourceCurve);
    graphics.postProcessDisplayGamma = static_cast<uint8_t>(displayCurve);
    graphics.postProcessGammaSource = static_cast<uint8_t>(sourceCurve);
    graphics.sharpenStrength = ce::sharpen::ClampStrength(config.graphics.sharpenStrength);
    graphics.sharpenIntensity = ce::sharpen::ClampIntensity(config.graphics.sharpenIntensity);
    graphics.keepColorCalibration = config.graphics.keepColorCalibration;
    graphics.nvLodSpreadFix = config.graphics.nvLodSpreadFix;
    graphics.legacyD3DNativeOverlay = config.graphics.legacyD3DNativeOverlay;
    graphics.forceRayReconstruction = config.graphics.forceRayReconstruction;
    graphics.rayReconstructionOptimalSettings = config.graphics.rayReconstructionOptimalSettings;
    graphics.disablePostProcessingEffects = config.graphics.disablePostProcessingEffects;
    graphics.tonemapperSharpen = config.graphics.tonemapperSharpen;
    graphics.internalFpsLimit = config.graphics.internalFpsLimit;
    graphics.internalAnisotropicFiltering = config.graphics.internalAnisotropicFiltering;
    graphics.internalTextureMipBias = config.graphics.internalTextureMipBias;
    graphics.displayGamma = config.graphics.displayGamma;
    graphics.depthOfField = config.graphics.depthOfField;
    graphics.dlssSuperResolution = config.graphics.dlssSuperResolution;
    graphics.dlssScreenPercentage = config.graphics.dlssScreenPercentage;
    graphics.hdrOutput = config.graphics.hdrOutput;
    graphics.hdrPeakLuminance = config.graphics.hdrPeakLuminance;
    graphics.hdrPaperWhite = config.graphics.hdrPaperWhite;
    graphics.hdrUiLuminance = config.graphics.hdrUiLuminance;
    graphics.hdrMinLuminance = config.graphics.hdrMinLuminance;
    graphics.hdrColorGamut = config.graphics.hdrColorGamut;
    graphics.ue5CustomCVarOverrideMask = config.graphics.ue5CustomCVarOverrideMask;
    memcpy(graphics.ue5CustomCVarOverrideValues, config.graphics.ue5CustomCVarOverrideValues.data(),
           sizeof(graphics.ue5CustomCVarOverrideValues));
    graphics.prerenderLimit = config.graphics.cpuPrerenderLimit;
    graphics.backbufferCount = config.graphics.backbufferCount;
    graphics.sgssaa = config.graphics.sgssaa;
    graphics.disableAutoMipBias = config.graphics.disableAutoMipBias;
    strncpy(graphics.dlssAutoExposure, config.graphics.dlssAutoExposure.c_str(), sizeof(graphics.dlssAutoExposure) - 1);
    graphics.dlssAutoExposure[sizeof(graphics.dlssAutoExposure) - 1] = '\0';
    strncpy(graphics.dlssExposureNormalization, config.graphics.dlssExposureNormalization.c_str(), sizeof(graphics.dlssExposureNormalization) - 1);
    graphics.dlssExposureNormalization[sizeof(graphics.dlssExposureNormalization) - 1] = '\0';

    graphics.dlssPresetDLAA = ParseDlssPreset(config.graphics.dlssPresetDLAA);
    graphics.dlssPresetQuality = ParseDlssPreset(config.graphics.dlssPresetQuality);
    graphics.dlssPresetBalanced = ParseDlssPreset(config.graphics.dlssPresetBalanced);
    graphics.dlssPresetPerformance = ParseDlssPreset(config.graphics.dlssPresetPerformance);
    graphics.dlssPresetUltraPerformance = ParseDlssPreset(config.graphics.dlssPresetUltraPerformance);
    graphics.dlssPresetUltraQuality = ParseDlssPreset(config.graphics.dlssPresetUltraQuality);

    graphics.dlssRRPresetDLAA = ParseDlssRRPreset(config.graphics.dlssRRPresetDLAA);
    graphics.dlssRRPresetQuality = ParseDlssRRPreset(config.graphics.dlssRRPresetQuality);
    graphics.dlssRRPresetBalanced = ParseDlssRRPreset(config.graphics.dlssRRPresetBalanced);
    graphics.dlssRRPresetPerformance = ParseDlssRRPreset(config.graphics.dlssRRPresetPerformance);
    graphics.dlssRRPresetUltraPerformance = ParseDlssRRPreset(config.graphics.dlssRRPresetUltraPerformance);
    graphics.dlssRRPresetUltraQuality = ParseDlssRRPreset(config.graphics.dlssRRPresetUltraQuality);

    graphics.dlssSRPreset = ParseDlssPreset(config.graphics.dlssSRPreset);
    graphics.dlssRRPreset = ParseDlssRRPreset(config.graphics.dlssRRPreset);
    graphics.dlssSharpening = ParseDlssSharpening(config.graphics.dlssSharpening);
    graphics.dlssFGFactor = config.graphics.parsed.dlssFGFactor;
    graphics.dlssFGPreset = NormalizeDLSSFGPreset(config.graphics.parsed.fgPreset);
    graphics.dlssFGMode = IsDlssFGMode(config.graphics.parsed.fgMode) ? config.graphics.parsed.fgMode
                                                                      : kDlssFGModeDefault;
    graphics.dlssFGFixedCount = NormalizeDlssFGCount(config.graphics.parsed.fgFixedCount);
    graphics.dlssFGDynamicMax = NormalizeDlssFGCount(config.graphics.parsed.fgDynamicMax);
    graphics.dlssFGTargetFps = NormalizeDlssFGTargetFps(config.graphics.parsed.fgTargetFps);
    strncpy(graphics.dlssSrDllPath, config.graphics.dlssSrDllPath.c_str(), sizeof(graphics.dlssSrDllPath) - 1);
    graphics.dlssSrDllPath[sizeof(graphics.dlssSrDllPath) - 1] = '\0';
    strncpy(graphics.dlssRrDllPath, config.graphics.dlssRrDllPath.c_str(), sizeof(graphics.dlssRrDllPath) - 1);
    graphics.dlssRrDllPath[sizeof(graphics.dlssRrDllPath) - 1] = '\0';
    strncpy(graphics.dlssFgDllPath, config.graphics.dlssFgDllPath.c_str(), sizeof(graphics.dlssFgDllPath) - 1);
    graphics.dlssFgDllPath[sizeof(graphics.dlssFgDllPath) - 1] = '\0';
    strncpy(graphics.streamlineDllPath, config.graphics.streamlineDllPath.c_str(),
            sizeof(graphics.streamlineDllPath) - 1);
    graphics.streamlineDllPath[sizeof(graphics.streamlineDllPath) - 1] = '\0';
    strncpy(graphics.dlssDebugOverlay, config.graphics.dlssDebugOverlay.c_str(),
            sizeof(graphics.dlssDebugOverlay) - 1);
    graphics.dlssDebugOverlay[sizeof(graphics.dlssDebugOverlay) - 1] = '\0';
    graphics.ngxOtaMode = ParseNgxOtaMode(config.graphics.ngxOta);
    graphics.ngxLogLevel = ParseNgxLogLevel(config.graphics.ngxLog);
    sharedMemory->configVersion.fetch_add(1, std::memory_order_release);

    sharedMemory->BeginWriteOverlayConfig();
    sharedMemory->overlayConfig = config.overlay;
    sharedMemory->EndWriteOverlayConfig();

    sharedMemory->SetGpuPriority(config.video.gpuPriority);
    if (config.copyQueuePriority == "low")
        sharedMemory->SetCopyQueuePriority(0);
    else if (config.copyQueuePriority == "high")
        sharedMemory->SetCopyQueuePriority(2);
    else
        sharedMemory->SetCopyQueuePriority(1);
    sharedMemory->SetFenceWaitMode(config.fenceWaitMode);
    sharedMemory->SetUseGameQueue(config.useGameQueue);

    sharedMemory->fpsLimiter.SetCaptureSyncEnabled(config.fpsLimiter.captureSyncEnabled);
    sharedMemory->fpsLimiter.SetCaptureSyncMultiplier(config.fpsLimiter.captureSyncMultiplier);
    sharedMemory->fpsLimiter.SetCaptureSyncLimiterMode(
        static_cast<uint32_t>(config.fpsLimiter.captureSyncLimiterMode));
    sharedMemory->fpsLimiter.SetGeneralEnabled(config.fpsLimiter.generalEnabled);
    sharedMemory->fpsLimiter.SetGeneralFps(config.fpsLimiter.generalFps);
    sharedMemory->fpsLimiter.SetGeneralLimiterMode(static_cast<uint32_t>(config.fpsLimiter.generalLimiterMode));
    sharedMemory->fpsLimiter.SetCaptureFps(config.video.fps);
    sharedMemory->fpsLimiter.SetUseVFR(config.video.useVFR);

    const uint64_t summaryHash =
        std::hash<std::string>{}(std::string(graphics.vsyncMode)) ^
        (std::hash<std::string>{}(std::string(graphics.anisotropicFiltering)) << 1) ^
        (std::hash<std::string>{}(std::string(graphics.samplerOverrideMode)) << 2) ^
        (std::hash<std::string>{}(std::string(graphics.mipMapping)) << 3) ^
        (std::hash<std::string>{}(std::string(graphics.mipBias)) << 4) ^
        (std::hash<std::string>{}(std::string(graphics.mipBiasMin)) << 5) ^
        (std::hash<std::string>{}(std::string(graphics.mipBiasMax)) << 6) ^
        (static_cast<uint64_t>(graphics.forceMipBiasClamp) << 36) ^
        (static_cast<uint64_t>(graphics.keepColorCalibration) << 49) ^
        (static_cast<uint64_t>(graphics.backbufferCount) << 3) ^
        (static_cast<uint64_t>(sharedMemory->fpsLimiter.GetGeneralFps()) << 4) ^
        (static_cast<uint64_t>(sharedMemory->fpsLimiter.GetGeneralEnabled()) << 5) ^
        (static_cast<uint64_t>(graphics.dlssSRPreset) << 6) ^
        (static_cast<uint64_t>(config.logLevel) << 7) ^
        (static_cast<uint64_t>(sharedMemory->overlayConfig.observerPolicyOnly) << 8) ^
        (static_cast<uint64_t>(sharedMemory->overlayConfig.observerStartupPresentOnly) << 9) ^
        // The publication summary is the only record that a setting reached the
        // hook. Leaving the overlay booleans out of the hash made a live
        // screenshot_include_overlay change publish completely silently.
        (static_cast<uint64_t>(sharedMemory->overlayConfig.showOverlay) << 18) ^
        (static_cast<uint64_t>(sharedMemory->overlayConfig.observerOnly) << 19) ^
        (static_cast<uint64_t>(sharedMemory->overlayConfig.captureIncludeOverlay) << 20) ^
        (static_cast<uint64_t>(sharedMemory->overlayConfig.screenshotIncludeOverlay) << 21) ^
        (static_cast<uint64_t>(sharedMemory->overlayConfig.captureIncludeThirdPartyOverlays) << 47) ^
        (static_cast<uint64_t>(sharedMemory->overlayConfig.screenshotIncludeThirdPartyOverlays) << 48) ^
        (static_cast<uint64_t>(sharedMemory->overlayConfig.frameTimeSource) << 32) ^
        (static_cast<uint64_t>(sharedMemory->overlayConfig.showSystemLatency) << 33) ^
        // A live sharpen change has to show up in the publication summary or a
        // session log cannot prove the setting ever reached the hook.
        (static_cast<uint64_t>(graphics.postProcessDisplayGamma) << 34) ^
        (static_cast<uint64_t>(graphics.postProcessGammaSource) << 36) ^
        (static_cast<uint64_t>(graphics.sharpenMode) << 24) ^
        (static_cast<uint64_t>(graphics.sharpenColorSpace) << 26) ^
        (std::hash<float>{}(graphics.sharpenStrength) << 28) ^
        (std::hash<float>{}(graphics.sharpenIntensity) << 30) ^
        (static_cast<uint64_t>(graphics.forceRayReconstruction) << 10) ^
        (static_cast<uint64_t>(graphics.rayReconstructionOptimalSettings) << 11) ^
        (static_cast<uint64_t>(graphics.disablePostProcessingEffects) << 12) ^
        (std::hash<float>{}(graphics.tonemapperSharpen) << 13) ^
        (std::hash<float>{}(graphics.internalFpsLimit) << 14) ^
        (static_cast<uint64_t>(graphics.internalAnisotropicFiltering) << 15) ^
        (std::hash<float>{}(graphics.internalTextureMipBias) << 16) ^
        (std::hash<float>{}(graphics.displayGamma) << 17) ^
        (static_cast<uint64_t>(graphics.depthOfField) << 22) ^
        (static_cast<uint64_t>(graphics.dlssSuperResolution) << 23) ^
        (std::hash<float>{}(graphics.dlssScreenPercentage) << 24) ^
        (static_cast<uint64_t>(graphics.hdrOutput) << 25) ^
        (static_cast<uint64_t>(graphics.hdrPeakLuminance) << 26) ^
        (std::hash<float>{}(graphics.hdrPaperWhite) << 27) ^
        (std::hash<float>{}(graphics.hdrUiLuminance) << 28) ^
        (std::hash<float>{}(graphics.hdrMinLuminance) << 29) ^
        (static_cast<uint64_t>(graphics.hdrColorGamut) << 30) ^
        std::hash<std::string>{}(graphics.dlssSrDllPath) ^
        std::hash<std::string>{}(graphics.dlssRrDllPath) ^
        std::hash<std::string>{}(graphics.dlssFgDllPath) ^
        std::hash<std::string>{}(graphics.streamlineDllPath) ^
        std::hash<std::string>{}(graphics.dlssDebugOverlay) ^
        (static_cast<uint64_t>(graphics.dlssFGPreset) << 31) ^
        (static_cast<uint64_t>(graphics.ngxOtaMode) << 32) ^
        (static_cast<uint64_t>(graphics.ngxLogLevel) << 34) ^
        (static_cast<uint64_t>(graphics.dlssFGMode) << 35) ^
        (static_cast<uint64_t>(graphics.dlssFGFixedCount) << 38) ^
        (static_cast<uint64_t>(graphics.dlssFGDynamicMax) << 41) ^
        (static_cast<uint64_t>(graphics.dlssFGTargetFps) << 44) ^
        graphics.ue5CustomCVarOverrideMask;

    uint64_t completeSummaryHash = summaryHash;
    for (std::size_t index = 0; index < UE5_CVAR_OVERRIDE_CAPACITY; ++index) {
        if (graphics.ue5CustomCVarOverrideMask & (uint64_t{1} << index))
            completeSummaryHash = (completeSummaryHash * 1099511628211ull) ^
                                  graphics.ue5CustomCVarOverrideValues[index];
    }

    if (completeSummaryHash != configSummaryHash) {
        LogInfo(
            "[Inject] SharedMem config updated: logLevel=%s vsync=%s af=%s sampler=%s mip=%s mipBias=%s "
            "mode=%s mipBiasLimits=%s..%s mipBiasClamp=%d cpuPrerender=%.2f "
            "backBuffer=%d fpsLimit=%d(%s) overlayEnabled=%d observerOnly=%d observerPolicyOnly=%d "
            "observerStartupPresentOnly=%d captureOverlay=%d screenshotOverlay=%d "
            "captureThirdPartyOverlays=%d screenshotThirdPartyOverlays=%d frameTiming=%s systemLatency=%d "
            "dlssAutoExp=%s sharpen=%.2f srPreset=%u rrPreset=%u fgPreset=%u indicator=%s "
            "fgMode=%s fgFixed=%u fgDynMax=%u fgTargetFps=%u "
            "sharpen=%s/%.2f/%.2f/%s gamma=%s->%s keepCalibration=%d "
            "runtimePaths=%d%d%d%d ngxOta=%u ngxLog=%u forceRR=%d ue5RROptimal=%d "
            "ue5DisablePost=%d ue5Sharpen=%.2f ue5InternalFpsLimit=%.2f ue5InternalAF=%d "
            "ue5InternalTextureMipBias=%.2f ue5DisplayGamma=%.2f ue5DepthOfField=%d ue5DlssSR=%d "
            "ue5DlssScreenPercentage=%.2f ue5HdrOutput=%d ue5HdrPeak=%d ue5HdrPaperWhite=%.1f "
            "ue5HdrUiLuminance=%.1f ue5HdrMinLuminance=%.4f ue5HdrColorGamut=%d "
            "ue5CustomMask=0x%016llX",
            LogLevelToConfigString(config.logLevel), graphics.vsyncMode, graphics.anisotropicFiltering,
            graphics.samplerOverrideMode, graphics.mipMapping, graphics.mipBias, graphics.mipBiasMode,
            graphics.mipBiasMin, graphics.mipBiasMax, graphics.forceMipBiasClamp ? 1 : 0,
            graphics.prerenderLimit, graphics.backbufferCount,
            sharedMemory->fpsLimiter.GetGeneralFps(),
            sharedMemory->fpsLimiter.GetGeneralEnabled() ? "ON" : "OFF", sharedMemory->overlayConfig.showOverlay,
            sharedMemory->overlayConfig.observerOnly, sharedMemory->overlayConfig.observerPolicyOnly,
            sharedMemory->overlayConfig.observerStartupPresentOnly,
            sharedMemory->overlayConfig.captureIncludeOverlay,
            sharedMemory->overlayConfig.screenshotIncludeOverlay,
            sharedMemory->overlayConfig.captureIncludeThirdPartyOverlays,
            sharedMemory->overlayConfig.screenshotIncludeThirdPartyOverlays,
            sharedMemory->overlayConfig.frameTimeSource == FrameTimeSource::DisplayChange ? "display-change"
                                                                                           : "presentation",
            sharedMemory->overlayConfig.showSystemLatency,
            graphics.dlssAutoExposure,
            graphics.dlssSharpening, graphics.dlssSRPreset, graphics.dlssRRPreset,
            graphics.dlssFGPreset, graphics.dlssDebugOverlay,
            DlssFGModeName(graphics.dlssFGMode), static_cast<unsigned>(graphics.dlssFGFixedCount),
            static_cast<unsigned>(graphics.dlssFGDynamicMax), static_cast<unsigned>(graphics.dlssFGTargetFps),
            ce::sharpen::ModeName(static_cast<ce::sharpen::Mode>(graphics.sharpenMode)),
            graphics.sharpenStrength, graphics.sharpenIntensity,
            ce::sharpen::ConfiguredSpaceName(static_cast<ce::sharpen::ConfiguredSpace>(graphics.sharpenColorSpace)),
            ce::gamma::Name(static_cast<ce::gamma::Curve>(graphics.postProcessGammaSource)),
            ce::gamma::Name(static_cast<ce::gamma::Curve>(graphics.postProcessDisplayGamma)),
            graphics.keepColorCalibration ? 1 : 0,
            graphics.dlssSrDllPath[0] ? 1 : 0, graphics.dlssRrDllPath[0] ? 1 : 0,
            graphics.dlssFgDllPath[0] ? 1 : 0, graphics.streamlineDllPath[0] ? 1 : 0,
            static_cast<unsigned>(graphics.ngxOtaMode), static_cast<unsigned>(graphics.ngxLogLevel),
            graphics.forceRayReconstruction ? 1 : 0,
            static_cast<int>(graphics.rayReconstructionOptimalSettings),
            graphics.disablePostProcessingEffects ? 1 : 0, graphics.tonemapperSharpen,
            graphics.internalFpsLimit, graphics.internalAnisotropicFiltering,
            graphics.internalTextureMipBias, graphics.displayGamma, graphics.depthOfField,
            graphics.dlssSuperResolution, graphics.dlssScreenPercentage, graphics.hdrOutput,
            graphics.hdrPeakLuminance, graphics.hdrPaperWhite, graphics.hdrUiLuminance,
            graphics.hdrMinLuminance, graphics.hdrColorGamut,
            static_cast<unsigned long long>(graphics.ue5CustomCVarOverrideMask));
        configSummaryHash = completeSummaryHash;
    }
}
