// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The [Graphics], [DLSS], [UE5], [ThirdParty], [UI] and [Runtime] sections of the settings schema: the
// Enhancements page (graphics, DLSS and Unreal overrides), the injected hook's user DLLs, the desktop window
// and the helper transport. Owners: config_load_core.cpp (LoadGraphicsSettings), config_load_ue5.cpp,
// config_load_third_party.cpp and config_load_misc.cpp (LoadUiSettings).
#include "common/config/config_schema_entries.h"
#include "common/config/config_schema_internal.h"
#include "common/config/config_defaults.h"

namespace ce::config::detail {
namespace {

using namespace ce::config::defaults;

constexpr const char* kSamplerOverrideValues[] = {"safe", "aggressive"};
constexpr const char* kMipMappingValues[] = {"default", "nearest", "bilinear", "trilinear"};
constexpr const char* kSharpenValues[] = {"off", "cas", "rcas"};
constexpr const char* kSharpenColorSpaceValues[] = {"auto", "direct", "gamma"};
constexpr const char* kDisplayGammaValues[] = {"default", "2.2", "2.4", "srgb"};
// The source curve may not be "default": an unspecified source has to name the curve it expects.
constexpr const char* kGammaSourceValues[] = {"2.2", "2.4", "srgb"};
constexpr const char* kNgxOtaValues[] = {"default", "off", "on"};
constexpr const char* kNgxLogValues[] = {"default", "off", "on", "verbose"};
constexpr const char* kDlssFgModeValues[] = {"default", "off", "fixed", "auto", "dynamic"};
constexpr const char* kRayReconstructionValues[] = {"default", "off", "light", "medium", "high", "full"};
// default leaves the engine's own value alone; on and off write the documented CVar in that direction.
constexpr const char* kUe5ToggleValues[] = {"default", "on", "off"};
constexpr const char* kIsolatedHelperValues[] = {"auto", "on", "off"};

}  // namespace

std::vector<SchemaEntry> BuildTweaksSchema() {
    std::vector<SchemaEntry> entries;
    const uint32_t live = kProfileOverridable | kAppliesLive;

    // ---- [Graphics]: the sampler and post-process overrides ----
    // The hook owns these vocabularies; an unknown value leaves the application's own state.
    entries.push_back(Text("Graphics", "vsync_mode", kGraphicsVsyncMode, live));
    entries.push_back(Text("Graphics", "anisotropic_filtering", kGraphicsAnisotropicFiltering, live));
    entries.push_back(Enum("Graphics", "sampler_override_mode", kGraphicsSamplerOverrideMode,
                           kSamplerOverrideValues, live));
    entries.push_back(Enum("Graphics", "mip_mapping", kGraphicsMipMapping, kMipMappingValues, live));
    // default, or a bias such as 0.5 or -0.5.
    entries.push_back(Text("Graphics", "mip_bias", kGraphicsMipBias, live));
    entries.push_back(Text("Graphics", "mip_bias_mode", kGraphicsMipBiasMode, live));
    // The bounds on the final bias; default means the application keeps choosing it.
    entries.push_back(Text("Graphics", "mip_bias_min", kGraphicsMipBiasMin, live));
    entries.push_back(Text("Graphics", "mip_bias_max", kGraphicsMipBiasMax, live));
    entries.push_back(Bool("Graphics", "force_mip_bias_clamp", kGraphicsForceMipBiasClamp, live));
    entries.push_back(Bool("Graphics", "nv_lod_spread_fix", kGraphicsNvLodSpreadFix, live));
    entries.push_back(Bool("Graphics", "legacy_d3d_native_overlay", kGraphicsLegacyD3dNativeOverlay, live));
    entries.push_back(Text("Graphics", "msaa_samples", kGraphicsMsaaSamples, live));
    entries.push_back(Enum("Graphics", "sharpen", kGraphicsSharpen, kSharpenValues, live));
    // The two sharpen weights are 0..1 inside each effect's native range; the mode is the only switch.
    entries.push_back(WithAliases(
        Float("Graphics", "sharpen_contrast", kGraphicsSharpenContrast, kGraphicsSharpenContrastMin,
              kGraphicsSharpenContrastMax, live),
        "sharpen_strength"));
    entries.push_back(WithAliases(Float("Graphics", "sharpen_amount", kGraphicsSharpenAmount,
                                        kGraphicsSharpenAmountMin, kGraphicsSharpenAmountMax, live),
                                  "sharpen_intensity"));
    entries.push_back(
        Enum("Graphics", "sharpen_color_space", kGraphicsSharpenColorSpace, kSharpenColorSpaceValues, live));
    entries.push_back(Enum("Graphics", "display_gamma", kGraphicsDisplayGamma, kDisplayGammaValues, live));
    entries.push_back(Enum("Graphics", "gamma_source", kGraphicsGammaSource, kGammaSourceValues, live));
    // Hooks Windows' gamma functions inside the game. A ramp the game set before that stays until it is restarted.
    entries.push_back(Bool("Graphics", "keep_color_calibration", kGraphicsKeepColorCalibration,
                           kProfileOverridable | kRequiresGameRestart | kAntiCheatSensitive));
    // -1 leaves the application's own frame pacing alone; 0 serializes it fully and 1..6 queue that many frames.
    entries.push_back(Float("Graphics", "cpu_prerender_limit", kGraphicsCpuPrerenderLimit,
                            kGraphicsCpuPrerenderLimitMin, kGraphicsCpuPrerenderLimitMax, live));
    // -1 leaves the swap chain to the application; otherwise 2..6 buffers.
    entries.push_back(Int("Graphics", "backbuffer_count", kGraphicsBackbufferCount, kGraphicsBackbufferCountMin,
                          kGraphicsBackbufferCountMax, live));
    entries.push_back(Bool("Graphics", "sgssaa", kGraphicsSgssaa, live));
    entries.push_back(Bool("Graphics", "disable_auto_mip_bias", kGraphicsDisableAutoMipBias, live));

    // ---- [DLSS]: presets, frame generation and the runtime overrides ----
    entries.push_back(WithAliases(Text("DLSS", "dlss_auto_exposure", kDlssAutoExposure, live),
                                  "Graphics.dlss_auto_exposure"));
    entries.push_back(WithAliases(Text("DLSS", "dlss_exposure_normalization", kDlssExposureNormalization, live),
                                  "Graphics.dlss_exposure_normalization"));
    // The seven Super Resolution and the seven Ray Reconstruction presets: default, or a preset letter.
    entries.push_back(WithAliases(Text("DLSS", "dlss_preset_dlaa", kDlssPreset, live), "Graphics.dlss_preset_dlaa"));
    entries.push_back(
        WithAliases(Text("DLSS", "dlss_preset_quality", kDlssPreset, live), "Graphics.dlss_preset_quality"));
    entries.push_back(
        WithAliases(Text("DLSS", "dlss_preset_balanced", kDlssPreset, live), "Graphics.dlss_preset_balanced"));
    entries.push_back(
        WithAliases(Text("DLSS", "dlss_preset_performance", kDlssPreset, live), "Graphics.dlss_preset_performance"));
    entries.push_back(WithAliases(Text("DLSS", "dlss_preset_ultra_performance", kDlssPreset, live),
                                  "Graphics.dlss_preset_ultra_performance"));
    entries.push_back(WithAliases(Text("DLSS", "dlss_preset_ultra_quality", kDlssPreset, live),
                                  "Graphics.dlss_preset_ultra_quality"));
    entries.push_back(WithAliases(Text("DLSS", "dlss_sr_preset", kDlssPreset, live), "Graphics.dlss_sr_preset"));
    entries.push_back(
        WithAliases(Text("DLSS", "dlss_rr_preset_dlaa", kDlssPreset, live), "Graphics.dlss_rr_preset_dlaa"));
    entries.push_back(
        WithAliases(Text("DLSS", "dlss_rr_preset_quality", kDlssPreset, live), "Graphics.dlss_rr_preset_quality"));
    entries.push_back(
        WithAliases(Text("DLSS", "dlss_rr_preset_balanced", kDlssPreset, live), "Graphics.dlss_rr_preset_balanced"));
    entries.push_back(WithAliases(Text("DLSS", "dlss_rr_preset_performance", kDlssPreset, live),
                                  "Graphics.dlss_rr_preset_performance"));
    entries.push_back(WithAliases(Text("DLSS", "dlss_rr_preset_ultra_performance", kDlssPreset, live),
                                  "Graphics.dlss_rr_preset_ultra_performance"));
    entries.push_back(WithAliases(Text("DLSS", "dlss_rr_preset_ultra_quality", kDlssPreset, live),
                                  "Graphics.dlss_rr_preset_ultra_quality"));
    entries.push_back(WithAliases(Text("DLSS", "dlss_rr_preset", kDlssPreset, live), "Graphics.dlss_rr_preset"));
    entries.push_back(WithAliases(Text("DLSS", "dlss_sharpening", kDlssSharpening, live), "Graphics.dlss_sharpening"));
    entries.push_back(WithAliases(Text("DLSS", "dlss_fg_factor", kDlssFgFactor, live), "Graphics.dlss_fg_factor"));
    entries.push_back(WithAliases(Text("DLSS", "dlss_fg_preset", kDlssFgPreset, live), "Graphics.dlss_fg_preset"));
    entries.push_back(
        WithAliases(Enum("DLSS", "dlss_fg_mode", kDlssFgMode, kDlssFgModeValues, live), "Graphics.dlss_fg_mode"));
    entries.push_back(
        WithAliases(Text("DLSS", "dlss_fg_fixed_count", kDlssFgFixedCount, live), "Graphics.dlss_fg_fixed_count"));
    entries.push_back(
        WithAliases(Text("DLSS", "dlss_fg_dynamic_max", kDlssFgDynamicMax, live), "Graphics.dlss_fg_dynamic_max"));
    entries.push_back(
        WithAliases(Text("DLSS", "dlss_fg_target_fps", kDlssFgTargetFps, live), "Graphics.dlss_fg_target_fps"));
    // A DLL path override is read when a process is injected, so a change applies to the next hooked game.
    const uint32_t injected = kProfileOverridable | kRequiresGameRestart | kAntiCheatSensitive;
    entries.push_back(
        WithAliases(Path("DLSS", "dlss_sr_dll_path", kDlssDllPath, injected), "Graphics.dlss_sr_dll_path"));
    entries.push_back(
        WithAliases(Path("DLSS", "dlss_rr_dll_path", kDlssDllPath, injected), "Graphics.dlss_rr_dll_path"));
    entries.push_back(
        WithAliases(Path("DLSS", "dlss_fg_dll_path", kDlssDllPath, injected), "Graphics.dlss_fg_dll_path"));
    entries.push_back(
        WithAliases(Path("DLSS", "streamline_dll_path", kDlssDllPath, injected), "Graphics.streamline_dll_path"));
    entries.push_back(WithAliases(Bool("DLSS", "streamline_upgrade", kStreamlineUpgrade, injected),
                                  "Graphics.streamline_upgrade"));
    // default leaves every over-the-air decision to the driver; off also clears Streamline's own OTA bits.
    entries.push_back(WithAliases(Enum("DLSS", "ngx_ota", kNgxOta, kNgxOtaValues, live), "Graphics.ngx_ota"));
    entries.push_back(WithAliases(Enum("DLSS", "ngx_log", kNgxLog, kNgxLogValues, live), "Graphics.ngx_log"));
    entries.push_back(WithAliases(Text("DLSS", "dlss_debug_overlay", kDlssDebugOverlay, live),
                                  "Graphics.dlss_debug_overlay"));

    // ---- [UE5]: process-local engine CVar overrides ----
    entries.push_back(WithAliases(
        Bool("UE5", "force_ray_reconstruction", kUe5ForceRayReconstruction, live), "DLSS.force_ray_reconstruction",
        "Graphics.force_ray_reconstruction"));
    entries.push_back(Enum("UE5", "ray_reconstruction_optimal_settings", kUe5RayReconstructionOptimalSettings,
                           kRayReconstructionValues, live));
    // A comma-separated final-precedence list of type-validated CVar values; off clears it.
    entries.push_back(List("UE5", "custom_cvar_overrides", kUe5CustomCvarOverrides, live));
    entries.push_back(Bool("UE5", "disable_post_processing_effects", kUe5DisablePostProcessingEffects, live));
    // default, or 0..10 for r.Tonemapper.Sharpen.
    entries.push_back(Text("UE5", "tonemapper_sharpen", kUe5TonemapperSharpen, live));
    // default, off, or 1..1000 for t.MaxFPS; fractional caps are accepted because the CVar is a float.
    entries.push_back(Text("UE5", "internal_fps_limit", kUe5InternalFpsLimit, live));
    // default, off, 1x, 2x, 4x, 8x or 16x for r.MaxAnisotropy and r.VT.MaxAnisotropy.
    entries.push_back(Text("UE5", "internal_anisotropic_filtering", kUe5InternalAnisotropicFiltering, live));
    // default, or a bias from -15 through 15; 0 is a real value here, not "off".
    entries.push_back(Text("UE5", "internal_texture_mip_bias", kUe5InternalTextureMipBias, live));
    // default (untouched), srgb, or a power curve from 1.0 through 3.0.
    entries.push_back(Text("UE5", "display_gamma", kUe5DisplayGamma, live));
    entries.push_back(Enum("UE5", "depth_of_field", kUe5DepthOfField, kUe5ToggleValues, live));
    entries.push_back(Enum("UE5", "dlss_super_resolution", kUe5DlssSuperResolution, kUe5ToggleValues, live));
    // default, a quality name such as quality or dlaa, or an explicit screen percentage from 25 through 100.
    entries.push_back(Text("UE5", "dlss_super_resolution_quality", kUe5DlssSuperResolutionQuality, live));
    entries.push_back(Enum("UE5", "hdr_output", kUe5HdrOutput, kUe5ToggleValues, live));
    // default, or a peak luminance from 80 through 10000 nits (r.HDR.Display.MaxLuminance).
    entries.push_back(Text("UE5", "hdr_peak_luminance", kUe5HdrPeakLuminance, live));
    // default, or 20..1000 nits for r.HDR.Display.MidLuminance.
    entries.push_back(Text("UE5", "hdr_paper_white", kUe5HdrPaperWhite, live));
    // default, or 20..1000 nits for r.HDR.UI.Luminance.
    entries.push_back(Text("UE5", "hdr_ui_luminance", kUe5HdrUiLuminance, live));
    // default, or 0.0001..10 nits for r.HDR.Display.MinLuminanceLog10.
    entries.push_back(Text("UE5", "hdr_min_luminance", kUe5HdrMinLuminance, live));
    // default, or rec709, dcip3, rec2020, aces or acescg.
    entries.push_back(Text("UE5", "hdr_color_gamut", kUe5HdrColorGamut, live));

    // ---- [ThirdParty]: the hook's early user DLLs ----
    // Each value is a file or a folder whose per-bitness default file name is appended at load time.
    entries.push_back(
        Path("ThirdParty", "reshade_dll_path", kThirdPartyDllPath, kProfileOverridable | kRequiresGameRestart |
                                                                         kAntiCheatSensitive));
    entries.push_back(
        Path("ThirdParty", "optiscaler_dll_path", kThirdPartyDllPath, kProfileOverridable | kRequiresGameRestart |
                                                                            kAntiCheatSensitive));
    entries.push_back(
        Path("ThirdParty", "specialk_dll_path", kThirdPartyDllPath, kProfileOverridable | kRequiresGameRestart |
                                                                        kAntiCheatSensitive));
    // A comma-separated list of DLL files; off clears a global list from a profile. The deprecated
    // custom_dll_path spelling is the same setting.
    entries.push_back(WithAliases(List("ThirdParty", "custom_dll_paths", kThirdPartyCustomDllPaths,
                                       kProfileOverridable | kRequiresGameRestart | kAntiCheatSensitive),
                                  "custom_dll_path"));

    // ---- [UI]: the desktop window's own settings ----
    // Read when the window opens, so a change applies to the next launch.
    entries.push_back(Bool("UI", "open_on_launch", kUiOpenOnLaunch, kProfileOverridable | kRequiresAppRestart));
    entries.push_back(Bool("UI", "show_config_keys", kUiShowConfigKeys));
    entries.push_back(Bool("UI", "first_run_done", kUiFirstRunDone));

    // ---- [Runtime]: the helper transport, fixed for the runtime's lifetime ----
    entries.push_back(
        Enum("Runtime", "isolated_helpers", kRuntimeIsolatedHelpers, kIsolatedHelperValues, kRequiresAppRestart));

    return entries;
}

}  // namespace ce::config::detail
