#pragma once

#include <windows.h>
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <map>
#include <string>
#include <vector>
#include "application_profile.h"
#include "benchmark_config.h"
#include "config_audio_routes.h"
#include "config_diagnostics.h"
#include "config_ini_reader.h"
#include "face_camera_config.h"
#include "pseudo_overlay_config.h"
#include "replay_buffer_config.h"
#include "streaming_config.h"
#include "common/ipc/shared_defs.h"

static constexpr int kMaxAudioSections = 8;

struct AudioConfig {
    enum SourceType { SystemAudio, Microphone, AppAudio };

    bool enabled;
    std::string device;       // Device ID or Name
    std::string processName;  // Process name for app audio (e.g., "chrome.exe")
    DWORD processId = 0;      // Optional explicit PID (0 = use processName)
    SourceType sourceType = SystemAudio;
    std::vector<int> tracks;  // Target tracks
    std::string codec;
    int bitrate = 0;         // kbps; 0 = use codec default
    std::string sampleRate;  // "default", "44100", "48000", "96000"
    std::string bitDepth;    // "default", "16", "24", "32"
    bool downmix = false;
    int outputChannels = 0;          // resolved internal track layout; 0 = stereo fallback
    uint32_t outputChannelMask = 0;  // WAVEFORMATEXTENSIBLE/FFmpeg-compatible channel mask
    std::string trackTitle;          // resolved title of the track this source's encoder writes; "" = its number
    // Per-source capture latency in ms (this source's audio lands this late vs the video
    // content clock). Latency is a per-DEVICE-DOMAIN property, not really per-source:
    //   Domain 1 = default render endpoint: system loopback ([SystemAudio]/[SystemAudio.N]) AND
    //              every profile/legacy app process-loopback source capture the same endpoint, so
    //              they share ONE latency = [AudioSync] audio_capture_latency_ms (optionally
    //              auto-measured; see audio_latency_probe).
    //   Domain 2 = each microphone/input device: its own latency ([AudioSync] mic_capture_latency_ms
    //              or a per-mic capture_latency_ms override); it must NOT inherit the loopback value.
    // Override per section with capture_latency_ms. Used to equalize sources and delay video to
    // match. Measure with run_av_sync_matrix.py --raw-offset-gate (120 fps).
    float captureLatencyMs = 0.0f;
    // captureLatencyMs is what was measured for the output this source hears, not a wish of the settings. Where that
    // output changes during a recording, the new one's delay takes its place.
    bool captureLatencyMeasured = false;
    // Of a program: its sound is left out of a track that records the output it plays on anyway, where it would be heard
    // twice. The output can change while recording.
    bool onlyWhereOutputIsNot = false;
    // More-specific (or later equally specific) profile selectors that own
    // matching processes instead of this profile-local audio source.
    std::vector<WhitelistEntry> processExclusions;
};

// GPU Scaling Configuration
struct ScalingConfig {
    bool enabled = false;                     // Disabled by default
    std::string outputResolution = "native";  // "native", "720p", "1080p", "1440p", "4k", or "WxH"
    std::string quality = "normal";           // "normal", "best" (Usage mapping)
    int sharpness = 0;                        // 0-100 (Edge Enhancement level)

    // Parsed output dimensions (0 = use native/input)
    int outputWidth = 0;
    int outputHeight = 0;
};

struct VideoConfig {
    std::string encoder;  // "auto" (resolved by the media engine), "av1_nvenc", etc.
    int fps = 0;
    std::string container;
    // [Output] fragmented_mp4: mp4/mov written in fragments of about a second, so an interrupted recording stays
    // playable (mediaengine/mux/crash_safe_muxing.h). Off by default: a fragmented file cannot state its exact end.
    bool fragmentedMp4 = false;
    std::string outputDir;
    std::string activeProfile;  // UTF-8 application profile name, empty for default capture
    std::string rateControl;
    std::string bitrate;  // string to handle "75Mbps"
    std::string maxBitrate;
    std::string bufferSize;  // VBV/HRD buffer size; empty lets the encoder choose
    int keyframeInterval;
    std::string preset;
    std::string tuning;
    std::string multipass = "auto";
    std::string splitEncode = "0";  // 0 = disabled; 1 = driver-selected forced split; 2-4 = strip count
    std::string profile;
    std::string lookahead = "off";  // off, auto, or explicit depth 1-31
    bool spatialAq = false;
    bool temporalAq = false;
    int aqStrength = 0;  // 0 = NVENC automatic, otherwise 1-15
    int bFrames;
    std::string bRefMode = "auto";
    std::string customOptions;
    bool captureCursor = true;  // Include mouse cursor in recording
    ce::face_camera::Config faceCamera;

    // NVENC-specific settings
    int qp = 23;  // Quality value used for NVENC CQ/CQP modes (valid range depends on codec/mode)

    // AMD AMF encoder-specific settings (h264_amf, hevc_amf, av1_amf)
    std::string amfUsage = "transcoding";
    std::string amfPreset = "speed";
    int amfQp = 23;
    int amfAsyncDepth = 0;  // 0: auto, at least 16 and sized from the pipeline latency budget; 1-42 explicit
    bool amfPreencode = false;
    std::string amfPreanalysis = "auto";  // auto, disabled, enabled
    std::string amfLookahead = "off";     // off, auto, or explicit depth 1-41
    bool amfSpatialAq = false;
    bool amfTemporalAq = false;
    int amfAqStrength = 1;  // 0=low, 1=medium, 2=high
    bool amfHighMotionQualityBoost = false;
    std::string amfBRefMode = "auto";  // auto, disabled, enabled
    bool amfEnforceHrd = false;
    bool amfFillerData = false;

    // Intel oneVPL/Quick Sync settings (h264_qsv, hevc_qsv, av1_qsv)
    std::string qsvPreset = "veryfast";
    int qsvQp = 23;
    int qsvAsyncDepth = 0;  // 0: auto, sized from the pipeline latency budget; 1-64 explicit
    std::string qsvLowPower = "auto";    // auto, disabled, enabled
    std::string qsvLookahead = "off";    // off, auto, or explicit depth 1-100
    std::string qsvMbbRc = "auto";       // auto, disabled, enabled
    std::string qsvExtBrc = "auto";      // auto, disabled, enabled
    std::string qsvAdaptiveI = "auto";   // auto, disabled, enabled
    std::string qsvAdaptiveB = "auto";   // auto, disabled, enabled
    std::string qsvLowDelayBrc = "auto"; // auto, disabled, enabled
    std::string qsvScenario = "unknown";

    // Media Foundation encoder-specific settings (h264_mf, hevc_mf)
    std::string mfRateControl = "quality";  // default, cbr, pc_vbr, u_vbr, quality, ld_vbr, g_vbr, gld_vbr
    int mfQuality = 80;         // 0-100, quality target
    std::string mfScenario = "camera_record";  // live_streaming, archive, camera_record, etc.
    bool mfHwEncoding = true;   // Force hardware encoding
    int mfQualityVsSpeed = -1;  // -1 = MFT default, otherwise 0-100
    bool mfLowLatency = false;
    int gpuPriority = 0;        // GPU priority from config

    // Color & format settings (auto = select based on SDR/HDR)
    std::string bitDepth = "auto";           // "auto", "8", "10"
    std::string colorSpace = "auto";         // "auto", "bt709", "bt2020"
    std::string colorRange = "auto";         // "auto", "full", "limited"
    std::string chromaSubsampling = "auto";  // "auto", "420", "422", "444"
    int hdrNominalPeakNits = 1000;            // nominal compatibility metadata, 100-10000 nits

    // VFR Support
    bool useVFR = false;
    bool useVFR_AudioSync = false;

    // GPU Scaling
    ScalingConfig scaling;

    // Replay Buffer settings forwarded to VideoEncoder when replay mode is active.
    ce::replay::Config replayBuffer;
};

// [Runtime] isolated_helpers: whether the helper roles run as separate processes (crash isolation) or on runtime
// threads (DR-49). kAuto follows the client: CE_FEATURE_ISOLATED_HELPERS, which the app sets, means processes.
// kOn and kOff override the client either way.
enum class HelperIsolation : uint8_t {
    kAuto = 0,
    kOn = 1,
    kOff = 2,
};

// FPS limiter mode for FG-compatible and native low-latency frame pacing
enum class LimiterMode : uint32_t {
    kBasic = 0,   // CE's own timer cadence (FG-aware: the target is the displayed rate)
    // 1 was fg_fallback, which ran exactly the basic path; "fg_fallback" parses as kBasic.
    kNative = 2,  // NVIDIA Reflex: delegate pacing to Reflex pipeline via nvapi64.dll
    kAuto = 3,    // Auto: game-activated native pacing (Reflex) when present, basic otherwise
};

// An unrecognized (non-empty) mode logs through LogInvalidConfigBoundary and
// falls back to auto; the retired fg_fallback spellings warn once and parse as
// basic, the mode they always behaved like; `key` names the FpsLimiter key being parsed so the
// warning can point at it. Defined in config.cpp where that logger is visible.
LimiterMode ParseLimiterMode(const std::string& val, const char* key = "limiter_mode");

struct FpsLimiterConfig {
    // Capture-Synced Limiter (active during recording)
    bool captureSyncEnabled = false;
    int captureSyncMultiplier = 1;  // 1-8
    LimiterMode captureSyncLimiterMode = LimiterMode::kAuto;

    // General Limiter (active always, overridden by capture sync when recording)
    bool generalEnabled = false;
    int generalFps = 120;
    LimiterMode generalLimiterMode = LimiterMode::kAuto;
};

struct GraphicsConfig {
    std::string vsyncMode;             // "off", "fifo" (on), "adaptive", "mailbox"
    std::string anisotropicFiltering;  // "off", "2x", "4x", "8x", "16x"
    std::string samplerOverrideMode =
        "safe";              // "safe" protects special-purpose samplers; "aggressive" forces all ordinary samplers
    std::string mipMapping;  // "default", "nearest", "bilinear", "trilinear"
    std::string mipBias;     // "default", "0", "0.5", "-0.5", etc.
    std::string mipBiasMode = "strict";  // "strict", "offset", "base"
    // Bounds on the final bias; the application keeps choosing it otherwise.
    // "default" = no bound. See common/graphics/mip_bias_limits.h.
    std::string mipBiasMin = "default";
    std::string mipBiasMax = "default";
    bool forceMipBiasClamp = false;      // Force all texture mip bias values to 0
    // Force the NVIDIA GL/VK driver's FERMI_UNOPT_LOD_SPREAD path ON inside the
    // game process. Process-local; the driver files stay untouched.
    // Draw Direct3D 7 frames inside the application's real EndScene. The CPU
    // composite remains available for 2D blit/lock presentation paths.
    bool legacyD3DNativeOverlay = true;
    bool nvLodSpreadFix = false;
    std::string msaaSamples;             // "off", "2x", "4x", "8x"
    // Post-processing sharpen applied to the presented frame just before the
    // overlay draws, so CE's own overlay is never filtered.
    std::string sharpenMode = "off";         // "off", "cas", "rcas"
    std::string sharpenColorSpace = "auto";  // "auto", "direct", "gamma"
    // 0..1 inside each effect's native range. 0 is the mildest setting, not off;
    // sharpenMode is the only switch. See common/graphics/sharpen_policy.h.
    float sharpenStrength = 0.5f;
    // 0..1 weight of the filtered result against the original pixels. This one
    // is genuinely off at 0.
    float sharpenIntensity = 1.0f;
    // Generic SDR display compensation; separate from UE5's native displayGamma.
    std::string postProcessDisplayGamma = "default";
    std::string postProcessGammaSource = "2.2";
    float cpuPrerenderLimit = -1.0f;     // integer semantics: -1 = default, 0 = fully serialized, 1-6 = queued frames
    int backbufferCount = -1;            // -1 = app controlled, 2-6
    int frameLatency = 0;                // 0 = default, 1-6 (SetMaximumFrameLatency)
    bool sgssaa = false;                 // Enable Sparse Grid Supersampling
    bool disableAutoMipBias = false;     // Disable auto mip bias for SGSSAA
    std::string dlssAutoExposure;        // "default", "on", "off"
    std::string dlssExposureNormalization;
    // Persistently select the UE NVIDIA plugin's Ray Reconstruction denoiser
    // mode when that integration is already present and capable.
    bool forceRayReconstruction = false;
    // Persistently apply a graduated UE5 rendering-CVar preset for Ray
    // Reconstruction: 0=off, 1=light, 2=medium, 3=full.
    uint8_t rayReconstructionOptimalSettings = 0;
    // Disable UE5 sharpening, film grain, vignette, motion blur, and chromatic aberration.
    bool disablePostProcessingEffects = false;
    // -1 leaves the game/default bundle policy alone; otherwise r.Tonemapper.Sharpen 0..10.
    float tonemapperSharpen = -1.0f;
    // Override UE5's own engine frame rate limiter (t.MaxFPS), separate from the
    // CaptureEngine fps limiter. -1 leaves the engine alone, 0 disables the engine
    // limiter, a positive value caps it (fractional values such as 59.94 are accepted).
    float internalFpsLimit = -1.0f;
    // Override UE5's internal anisotropic filtering with one shared level applied to
    // both r.MaxAnisotropy and r.VT.MaxAnisotropy. 0 leaves the engine alone, 1..16
    // is the AF level (1 disables anisotropic filtering).
    int internalAnisotropicFiltering = 0;
    // UE's own texture mip bias (r.MipMapLODBias): negative sharpens, positive
    // blurs, and 0 is a real setting rather than "off". Anything outside UE's
    // accepted -15..15 range means the engine is left alone.
    float internalTextureMipBias = 1000.0f;
    // UE's display gamma transform: negative leaves the engine alone, 0 selects
    // the piecewise sRGB/Rec709 transform, 1.0..3.0 a pure power curve.
    float displayGamma = -1.0f;
    // UE's own depth of field (r.DepthOfFieldQuality): -1 leaves the engine
    // alone, 0 disables depth of field, 1 restores UE's default quality.
    int depthOfField = -1;
    // UE's DLSS Super Resolution path (the NVIDIA plugin's r.NGX.DLSS.Enable
    // plus the engine levers that route rendering through a third-party temporal
    // upscaler): -1 leaves the game alone, 0 disables it, 1 forces it on.
    int dlssSuperResolution = -1;
    // Screen percentage the forced DLSS SR path requests, which is what selects
    // its quality mode (100 = DLAA). Outside 25..100 leaves r.ScreenPercentage
    // alone; only written while dlssSuperResolution is on.
    float dlssScreenPercentage = 0.0f;
    // UE's HDR output (r.HDR.EnableHDROutput): -1 leaves the game alone, 0/1
    // force it off/on.
    int hdrOutput = -1;
    // HDR display parameters in nits; 0 or out of range leaves each CVar alone.
    // Peak is r.HDR.Display.MaxLuminance, paper white r.HDR.Display.MidLuminance
    // (the engine's nit level for 18% gray), UI luminance r.HDR.UI.Luminance, and
    // the black floor r.HDR.Display.MinLuminanceLog10 (converted to log10).
    int hdrPeakLuminance = 0;
    float hdrPaperWhite = 0.0f;
    float hdrUiLuminance = 0.0f;
    float hdrMinLuminance = 0.0f;
    // r.HDR.Display.ColorGamut: -1 leaves the engine alone, 0..4 selects the
    // output gamut (Rec709, DCI-P3, Rec2020, ACES, ACEScg).
    int hdrColorGamut = -1;
    // Type-validated raw values for supported UE5 CVars. The bit mask selects
    // entries by their stable kSpecs index; these values override every preset.
    uint64_t ue5CustomCVarOverrideMask = 0;
    std::array<uint32_t, UE5_CVAR_OVERRIDE_CAPACITY> ue5CustomCVarOverrideValues{};

    // DLSS Presets (Super Resolution)
    std::string dlssPresetDLAA;
    std::string dlssPresetQuality;
    std::string dlssPresetBalanced;
    std::string dlssPresetPerformance;
    std::string dlssPresetUltraPerformance;
    std::string dlssPresetUltraQuality;

    // Global Presets
    std::string dlssSRPreset;  // "default", "A"..."Z"
    std::string dlssRRPreset;  // "default", "A"..."Z"

    // Ray Reconstruction Presets
    std::string dlssRRPresetDLAA;
    std::string dlssRRPresetQuality;
    std::string dlssRRPresetBalanced;
    std::string dlssRRPresetPerformance;

    std::string dlssRRPresetUltraPerformance;
    std::string dlssRRPresetUltraQuality;

    // DLSS Sharpening: "default", "off", or float value (0.0 to 1.0)
    std::string dlssSharpening;
    std::string dlssFgFactor;  // "default", "2x" .. "6x"
    std::string dlssFgPreset;  // "default", "A"..."Z" (NVIDIA ships A and B so far)

    // DLSS Frame Generation driver-settings overrides, the NVIDIA Profile
    // Inspector equivalents. Delivered by answering the DLSS-G runtime's own
    // driver-settings read inside the game process; no driver profile is written.
    std::string dlssFgMode;         // "default", "off", "fixed", "auto", "dynamic"
    std::string dlssFgFixedCount;   // "default", "2x".."6x"
    std::string dlssFgDynamicMax;   // "default", "2x".."6x" (the dynamic ceiling)
    std::string dlssFgTargetFps;    // "default", "max_refresh", or 1..1000

    // Internal parsed versions for efficiency
    struct {
        uint32_t presetDLAA = 0;
        uint32_t presetQuality = 0;
        uint32_t presetBalanced = 0;
        uint32_t presetPerformance = 0;
        uint32_t presetUltraPerformance = 0;
        uint32_t presetUltraQuality = 0;

        uint32_t srPreset = 0;  // Global
        uint32_t rrPreset = 0;  // Global

        uint32_t rrPresetDLAA = 0;
        uint32_t rrPresetQuality = 0;
        uint32_t rrPresetBalanced = 0;
        uint32_t rrPresetPerformance = 0;
        uint32_t rrPresetUltraPerformance = 0;
        uint32_t rrPresetUltraQuality = 0;

        float dlssSharpening = -2.0f;  // -2.0 = default, -1.0 = off, else value
        int dlssFGFactor = 0;          // 0 = default, 2..6 = Frame Generation multiplier override
        uint32_t fgPreset = 0;         // 0 = default, 1-26 = A-Z Frame Generation render preset

        // Driver-settings channel. See dlss_frame_generation_policy.h for the
        // encodings; 0 always means "no override configured".
        uint8_t fgMode = 0;          // kDlssFGMode*
        uint8_t fgFixedCount = 0;    // 0, or 2..6 multiplier
        uint8_t fgDynamicMax = 0;    // 0, or 2..6 multiplier
        uint16_t fgTargetFps = 0;    // 0, kDlssFGTargetFpsMaxRefresh, or 1..1000

    } parsed;

    // DLL Overrides
    std::string dlssSrDllPath;
    std::string dlssRrDllPath;
    std::string dlssFgDllPath;
    std::string streamlineDllPath;
    // The config file assigns a non-empty streamline_dll_path anywhere (base or
    // any [Profile.*] section): some target may need the pre-import interposer
    // substitution, which is the only reason creator processes are touched.
    bool streamlineDllPathConfigured = false;
    // Run the streamline_dll_path runtime as a SECOND, CE-owned Streamline instead of
    // substituting the game's DLLs, so a 1.x title can drive a 2.x runtime (DLSS-G / MFG).
    // Off by default: it is more invasive than the path overrides and carries the same
    // anti-cheat warning. See hook/streamline/streamline_bridge_policy.h.
    bool streamlineUpgrade = false;

    // NVIDIA NGX over-the-air updates. "default" leaves every OTA decision to
    // the driver. "off" refuses the nvngx_update.exe launch, publishes
    // __NGX_DISABLE_UPDATER, and clears Streamline's own OTA preference bits.
    // "on" forces the opposite: the launch is never refused, an inherited
    // __NGX_DISABLE_UPDATER is cleared, and CE's own nvngx_*/sl.* path
    // overrides stand down so the driver's OTA files are what loads.
    std::string ngxOta;
    // NGX's own diagnostic log: "default" (untouched), "off", "on", "verbose".
    // Anything but "default" also routes NGX's log into the CE session
    // directory through __NGX_LOG_PATH_OVERRIDE.
    std::string ngxLog;

    // Debug
    std::string dlssDebugOverlay;  // "default", "on", "off"
};

// Third-party injectable tools (ReShade, OptiScaler, Special K) loaded by the
// injected hook from user-supplied paths. Each value is either an absolute DLL
// file path (loaded verbatim) or a directory whose per-bitness default file
// name is appended at load time. Empty disables a tool. These paths are
// consumed by the hook directly from config.ini and are deliberately NOT part
// of the shared-memory graphics ABI (no IPC layout change for new keys).
struct ThirdPartyConfig {
    std::string reshadeDllPath;
    std::string optiscalerDllPath;
    std::string specialkDllPath;
    std::vector<std::string> customDllPaths;
};

// PseudoOverlayConfig (the DesktopOverlay settings) lives in pseudo_overlay_config.h.

// Controller-ready DesktopOverlay settings resolved for one process-backed
// application profile. Profile selectors remain in ApplicationProfile; this
// compact view is what the dedicated pseudo-overlay thread needs at runtime.
struct PseudoOverlayApplicationConfig {
    std::string section;
    std::string processName;
    PseudoOverlayConfig settings;
    bool warningTarget = false;
    bool captureUsesInjection = false;
};

// Optional LibreHardwareMonitor bridge. The third-party managed library stays
// in the controller installation and is never loaded into an injected process.
struct HardwareSensorsConfig {
    // off: never launch; auto: launch when the required files exist; on: also
    // report a warning when the optional files are missing.
    std::string enabled = "auto";
    uint32_t pollIntervalMs = 1000;
    // auto: NVIDIA GPU values (single-GPU machines) and CPU clocks natively, everything else through the bridge;
    // native: never the bridge; lhm: everything through the bridge (libcengine 11, part 7).
    std::string backend = "auto";

    // Each selector is off, auto, or an exact LibreHardwareMonitor sensor
    // identifier such as /gpu-nvidia/0/temperature/0. The bridge reports a
    // metric it cannot actually read as unavailable rather than as a zero, so
    // every selector can default to auto: without elevation LibreHardwareMonitor
    // has no kernel driver and the CPU power/clock rails read exactly 0.
    std::string cpuTemperature = "auto";
    std::string gpuTemperature = "auto";
    std::string cpuPackagePower = "auto";
    std::string gpuPackagePower = "auto";
    std::string gpuFan = "auto";
    std::string cpuCoreClock = "auto";
    std::string gpuCoreClock = "auto";
    std::string gpuMemoryClock = "auto";
    std::string gpuVoltage = "auto";
};

// [UI] The CaptureEngine window: the local page the tray icon opens. The ini keys are open_on_launch,
// show_config_keys and first_run_done; the frontend reads them after the runtime reported ready.
struct UiConfig {
    bool openOnLaunch = true;     // A normal launch opens the window once ready; a silent launch never opens it
    bool showConfigKeys = false;  // Name the config.ini section and key of every setting in the window
    bool firstRunDone = false;    // The one-time first-run page was already shown
};

struct AppConfig {
    // General
    bool debugLogging = true;  // Legacy compatibility view: true when logLevel >= Debug
    LogLevel logLevel = LogLevel::Trace;
    std::string captureMethod;  // "inject", "wgc", "dxgi_dup", "auto", or profile-local "none"
    // Monitor-scope capture selector: auto, primary, window, cursor, or id:<DisplayConfig monitor path>.
    std::string captureMonitor = "auto";
    bool blackWhenNoFullscreenFocus = false;
    // auto_fullscreen_capture: backend for UNHOOKED fullscreen-like game
    // targets in auto mode. true ("dxgi_dup", default) captures the game's
    // monitor via DXGI duplication so the live hardware cursor plane is
    // preserved (WGC sessions demote the cursor to DWM-composed rendering);
    // false ("wgc_window"/"wgc") keeps window-scoped WGC capture.
    bool autoFullscreenPrefersDxgiDup = true;
    bool wgcSkipSplitDeviceFlush = false;
    // [Diagnostics] display_stall_trace: with trace logging, record the display pipeline in the elevation service and
    // save stall episodes into the log folder (up to 256 MB each). Read when the sensor process starts.
    bool displayStallTrace = false;
    bool wgcSameDeviceCapture = false;
    // When an A/V content delay is active, prefer uniform CFR cadence (closest-to-target
    // selection with monotonic + hard-cap guards) over per-tick delay-reservoir defense.
    // A GPU-bound source that under-delivers cannot sustain the reservoir; defending it
    // per-tick perturbs the otherwise-clean cadence into abnormal judder. When true the
    // realized content delay is allowed to float gracefully (track lengths/PTS unchanged).
    bool wgcActiveDelayUniformCadence = true;
    bool wgcSmoothnessBufferEnabled = true;
    uint32_t wgcSmoothnessBufferMaxMs = 300;
    uint32_t wgcSmoothnessBufferVramBudgetMb = 3000;
    // Retain the smoothness reservoir in the encoder's NV12/P010 when the
    // encode path allows it (same delay and frame count, 25-62% less VRAM;
    // llm-wiki/wgc-reservoir-vram-design.md). false keeps the RGB reservoir.
    bool wgcRetainedYuv = true;
    // 10-bit retained frames as packed P010 (16 instead of 24 bits per pixel,
    // the same codes; common/capture/packed_p010_layout.h). false keeps P010.
    bool wgcRetainedPackedP010 = true;
    // Diagnostic A/B switch only: off, mandatory, or full. Shipped default is off.
    std::string wgcVideoMemoryReservation = "off";
    // WGC smoothness floor: a baseline jitter-buffer delay engaged even when there is no
    // audio-latency content delay (video-only capture / low-confidence loopback probe), so WGC
    // never falls back to maximally-jitter-exposed near-live selection. "auto" (default) derives
    // the depth from measured startup WGC delivery jitter; an explicit value (ms) overrides; 0
    // disables the floor and reproduces the prior behavior exactly. Sync-neutral by construction
    // (never moves the audio anchor) and held fixed for the session. See capture_pipeline_policy.h.
    bool wgcSmoothnessFloorAuto = true;
    uint32_t wgcSmoothnessFloorMs = 0;  // explicit floor (ms); used only when wgcSmoothnessFloorAuto is false
    bool wgcAllowLossyBgra8Pool = false;
    std::string logFilePath;  // Path to captureengine.log

    std::string crashDumpDir;  // Optional relative subdirectory beneath logs/ for crash dumps

    // [Runtime] isolated_helpers (auto|on|off): see HelperIsolation. Read by the runtime at create; a later change
    // needs a new runtime.
    HelperIsolation helperIsolation = HelperIsolation::kAuto;

    // Performance (Priority Settings)
    std::string processPriority;        // idle, below_normal, normal, above_normal, high, realtime
    std::string gpuSchedulingPriority;  // auto, off, idle, below_normal, normal, above_normal, high, realtime
    std::string copyQueuePriority;      // low, normal, high (D3D12 overlay DIRECT queue priority)
    int fenceWaitMode = 1;              // 0=always, 1=first_only, 2=never (debug)
    bool useGameQueue = false;          // Use game's command queue for capture (reduces GPU contention)
    std::string startupCreatorHosts = "auto";  // auto | storefronts | off
    std::vector<WhitelistEntry> gameWhitelist;
    std::vector<WhitelistEntry> overlayWhitelist;
    std::vector<WhitelistEntry> wgcWindowTitles;
    std::vector<WhitelistEntry> profileWgcTargets;
    std::vector<WhitelistEntry> profileDxgiDupTargets;
    bool hasProcessPathSelectors = false;
    std::vector<ApplicationProfile> applicationProfiles;
    std::string activeProfile;  // UTF-8 application profile name, empty if no profile matched

    // Graphics Overrides
    GraphicsConfig graphics{};

    // Third-party DLL injection (ReShade / OptiScaler / Special K)
    ThirdPartyConfig thirdParty{};

    // Overlay
    OverlayConfig overlay{};

    // Optional out-of-process hardware telemetry used by the overlay.
    HardwareSensorsConfig hardwareSensors{};

    // Pseudo-overlay (for WGC capture, no injection)
    PseudoOverlayConfig pseudoOverlay{};

    // [UI] The desktop app's own window; a capture role only carries the values.
    UiConfig ui{};

    // Hotkeys
    struct HotkeyConfig {
        int vkey = 0;        // Virtual key code (e.g., VK_F9)
        bool ctrl = false;   // Ctrl modifier
        bool shift = false;  // Shift modifier
        bool alt = false;    // Alt modifier
        bool win = false;    // Windows key modifier

        // Get combined modifier flags for RegisterHotKey
        UINT GetModifiers() const {
            UINT mods = MOD_NOREPEAT;
            if (ctrl)
                mods |= MOD_CONTROL;
            if (shift)
                mods |= MOD_SHIFT;
            if (alt)
                mods |= MOD_ALT;
            if (win)
                mods |= MOD_WIN;
            return mods;
        }
    };

    HotkeyConfig hotkeyStartStop;
    HotkeyConfig hotkeyToggleOverlay;
    HotkeyConfig hotkeyScreenshot;
    HotkeyConfig hotkeyAudioOnly;
    HotkeyConfig hotkeyBenchmark;
    HotkeyConfig hotkeySaveReplay;
    HotkeyConfig hotkeyToggleReplay;
    HotkeyConfig hotkeyStream;

    ce::replay::Config replayBuffer;
    ce::live_stream::StreamingConfig streaming;
    BenchmarkConfig benchmark;

    // Screenshot
    std::string screenshotDir;  // Output directory (empty = "captures" next to exe)
    // "auto" preserves HDR; "bt709" tone-maps HDR to SDR PNG; "both" publishes an
    // HDR source as both variants of the one capture.
    std::string screenshotColorSpace = "both";
    std::string screenshotCaptureMethod = "auto";  // "auto", "wgc_monitor", or "wgc_window"

    // FPS Limiter
    FpsLimiterConfig fpsLimiter;

    // Video
    VideoConfig video;

    // Audio
    std::vector<AudioConfig> audioSources;  // System, Mic, etc.
    std::vector<AudioRoute> audioRoutes;    // every source section, recorded or not (config_audio_routes.h)

    // Render-endpoint (Domain 1) audio capture latency, in milliseconds: the system loopback
    // AND every app process-loopback source land this late vs the video content clock. WASAPI
    // GetStreamLatency() commonly returns 0 for render/process loopback (HDMI/AVR/Bluetooth),
    // so this is auto-measured at startup (render->loopback marker probe; see audio_latency_probe)
    // and/or set here as a manual override/fallback. CE corrects the offset by DELAYING video
    // content (audio/PTS untouched) and equalizing faster sources up to it; it never advances
    // live audio. A manual value > 0 takes precedence over auto-measurement. Applies to system +
    // app loopback sources only, NOT the microphone (see micCaptureLatencyMs). Default 0.
    // Measure with tools/run_av_sync_matrix.py --raw-offset-gate (120 fps).
    float audioCaptureLatencyMs = 0.0f;

    // Microphone/input (Domain 2) capture latency default, in milliseconds. Input devices
    // usually report a real GetStreamLatency and have their own latency distinct from the render
    // endpoint, so mics do NOT inherit audioCaptureLatencyMs. This is the fallback default for
    // [Microphone]/[Microphone.N] sources that do not set their own capture_latency_ms. Default 0.
    float micCaptureLatencyMs = 0.0f;

    // Enable the one-time render->loopback latency self-measurement (audio_latency_probe) that
    // auto-detects audioCaptureLatencyMs for the default render endpoint, cached per device. A
    // manual audioCaptureLatencyMs > 0 disables measurement for the render domain. Default true.
    bool audioLatencyAutodetect = true;

    // Screen-grab (WGC / DXGI duplication) video timestamps are composition/screen times that already trail
    // the application's Present by the flip-queue latency. When display timing is available for the
    // followed game, take that measured latency off the audio-latency delay on both the audio anchor and
    // the video delay instead of applying the full probe latency. Default true; false restores the plain
    // probe delay.
    bool screenGrabQueueCompensation = true;

    // Runtime-only A/V sync diagnosis populated by captureengine after config load. These are not
    // parsed from config.ini: the product must auto-detect, apply a manual override only when the
    // user explicitly configured one, or report low confidence instead of guessing.
    float avSyncResolvedRenderLatencyMs = 0.0f;
    std::string avSyncConfidence = "low";  // high, medium, or low
    std::string avSyncReason = "unresolved";
    bool avSyncUsedAudioProbe = false;
};

inline bool IsOverlayObserverOnly(const OverlayConfig& cfg) {
    return cfg.observerOnly;
}

inline bool IsOverlayObserverPolicyOnly(const OverlayConfig& cfg) {
    return cfg.observerOnly && cfg.observerPolicyOnly;
}

inline bool IsOverlayObserverStartupPresentOnly(const OverlayConfig& cfg) {
    return cfg.observerOnly && cfg.observerPolicyOnly && cfg.observerStartupPresentOnly;
}

inline bool IsOverlayDx12FocusAnalysis(const OverlayConfig& cfg) {
    return cfg.dx12FocusAnalysis;
}

inline bool IsDebugLoggingEnabled(LogLevel level) {
    return static_cast<int>(level) >= static_cast<int>(LogLevel::Debug);
}

inline bool IsTraceLoggingEnabled(LogLevel level) {
    return static_cast<int>(level) >= static_cast<int>(LogLevel::Trace);
}

inline bool IsAnyLoggingEnabled(LogLevel level) {
    return static_cast<int>(level) > static_cast<int>(LogLevel::Off);
}

inline const char* LogLevelToConfigString(LogLevel level) {
    switch (level) {
        case LogLevel::Off:
            return "off";
        case LogLevel::Error:
            return "error";
        case LogLevel::Warn:
            return "warn";
        case LogLevel::Info:
            return "info";
        case LogLevel::Debug:
            return "debug";
        case LogLevel::Trace:
            return "trace";
        default:
            return "debug";
    }
}

inline std::string NormalizeConfigToken(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return value;
}

inline LogLevel ParseLogLevelString(const std::string& rawValue, LogLevel defaultLevel = LogLevel::Trace) {
    const std::string value = NormalizeConfigToken(rawValue);
    if (value.empty()) {
        return defaultLevel;
    }
    if (value == "off" || value == "none") {
        return LogLevel::Off;
    }
    if (value == "error") {
        return LogLevel::Error;
    }
    if (value == "warn" || value == "warning") {
        return LogLevel::Warn;
    }
    if (value == "info") {
        return LogLevel::Info;
    }
    if (value == "debug" || value == "on" || value == "true") {
        return LogLevel::Debug;
    }
    if (value == "trace" || value == "verbose") {
        return LogLevel::Trace;
    }
    if (value == "false") {
        return LogLevel::Off;
    }
    return defaultLevel;
}

// Global Config Instance Access
// overrideProcessName / overrideProcessPath: Optional process identity to force
// app-specific overrides. A path-specific profile is preferred over a name-only
// profile when both match.
// diagnostics: Optional sink for every warning the load raises (config_diagnostics.h). The warnings
// are logged exactly as without it; the loaded config does not depend on it either.
// A missing file is created from the embedded template first. When it cannot be created (an unelevated process under
// Program Files after the user deleted it), the template's settings still apply (LoadDefaultConfigTemplate), never
// the parser's per-key fallbacks; a module without the template (the hook DLLs) keeps those fallbacks.
void LoadConfig(const std::string& path, AppConfig& config, const std::string& overrideProcessName = "",
                ConfigDiagnostics* diagnostics = nullptr, const std::string& overrideProcessPath = "");

// Writes the first-run config.ini (the executable's embedded template) at `path`, which must not exist yet: a file
// another process created first is kept. An elevated process also gives the new file the BUILTIN\Users Modify entry
// setup gives config.ini (common/platform/user_editable_access.h), so the person at the desktop can edit it without
// administrator rights. ERROR_SUCCESS, ERROR_FILE_EXISTS, or the Windows error that stopped it (nothing is left behind).
DWORD CreateDefaultConfig(const std::string& path);
// The same with the elevation decision made by the caller.
DWORD CreateDefaultConfig(const std::string& path, bool openToUsers);
// The same for a privileged process acting for the desktop user (the elevation service restoring a deleted file):
// creates `folder`\config.ini with the Users Modify entry. The folder must be a plain directory (no reparse point) and
// stays pinned for the call; nothing at the name is followed or replaced, and a file that did not land in the folder
// is removed. ERROR_SUCCESS, ERROR_FILE_EXISTS, ERROR_DIRECTORY (not a plain folder) or the Windows error.
DWORD CreateDefaultConfigInFolder(const std::wstring& folder);

// Loads the embedded first-run template - the settings a fresh config.ini holds - without touching any file: what
// applies while no config.ini exists and none can be created. The parser's per-key fallbacks are compatibility values
// for keys an older file lacks, not a configuration (they bind no screenshot hotkey, for one). False, `config`
// untouched, when the module embeds no template.
bool LoadDefaultConfigTemplate(AppConfig& config, const std::string& overrideProcessName = "",
                               ConfigDiagnostics* diagnostics = nullptr,
                               const std::string& overrideProcessPath = "");

// Every key the same template stores, as a lookup answers it; empty when the module embeds no template.
std::vector<ce::config_text::IniStoredValue> DefaultConfigValues();

// The same load from an already parsed document (ParseUtf8Ini, or an edit of one), so a candidate
// text can be validated before it is written anywhere. The document is read with the UTF-8 grammar
// of config_ini_reader.h: a file that LoadConfig reads through the ANSI profile API (non-UTF-8 text
// with high bytes) is not what ParseUtf8Ini makes of the same bytes. A missing file is not created,
// there is no file to create.
void LoadConfigFromDocument(const ce::config_text::IniDocument& document, AppConfig& config,
                            const std::string& overrideProcessName = "", ConfigDiagnostics* diagnostics = nullptr,
                            const std::string& overrideProcessPath = "");

// While alive, LoadConfig's informational narrative (profile matches, app-audio sources, parsed
// presets) is suppressed on the calling thread; warnings still log. For sweeps that resolve the
// same file for many targets, which would otherwise repeat that narrative once per target.
class ScopedQuietConfigLog {
public:
    ScopedQuietConfigLog();
    ~ScopedQuietConfigLog();
    ScopedQuietConfigLog(const ScopedQuietConfigLog&) = delete;
    ScopedQuietConfigLog& operator=(const ScopedQuietConfigLog&) = delete;
};

// capture_method accepts canonical values "inject", "wgc", "dxgi_dup", and "auto".
// "none" is used by application profiles that deliberately have no video route.
// Legacy explicit-WGC aliases ("screengrab", "framegrab") normalize to "wgc".
// DXGI Desktop Duplication aliases ("desktop_dup", "duplication",
// "dxgi_duplication") normalize to "dxgi_dup".
// An unrecognized (non-empty) value logs through LogInvalidConfigBoundary and
// falls back to "auto"; `section` names where the value came from so a profile
// override typo is attributed to its own profile. "auto" and empty are always
// accepted silently (empty = not configured), and a null `section` normalizes
// silently for a value another read of the same key already reports. The
// Is*CaptureMethod predicates below never log.
std::string NormalizeCaptureMethod(const std::string& val, const char* section = "Capture");
bool IsInjectCaptureMethod(const std::string& val);
bool IsWgcCaptureMethod(const std::string& val);
bool IsDxgiDupCaptureMethod(const std::string& val);
// True for any non-inject desktop/window grab family method (wgc or dxgi_dup).
bool IsScreenGrabCaptureMethod(const std::string& val);
bool IsAutoCaptureMethod(const std::string& val);
bool IsVideoCaptureDisabledMethod(const std::string& val);

// Parsing helpers
uint32_t ParseDlssPreset(const std::string& val);
uint32_t ParseDlssRRPreset(const std::string& val);
uint32_t ParseDlssFGPreset(const std::string& val);
float ParseDlssSharpening(const std::string& val);
uint8_t ParseNgxOtaMode(const std::string& val);
uint8_t ParseNgxLogLevel(const std::string& val);
int ParseDlssFGFactor(const std::string& val);
uint8_t ParseDlssFGMode(const std::string& val);
uint8_t ParseDlssFGCount(const std::string& val);
uint16_t ParseDlssFGTargetFps(const std::string& val);
std::vector<std::string> ParseThirdPartyCustomDllPaths(const std::string& val);
// e.g., "Ctrl+Shift+F9". A non-empty value that resolves to no key logs through
// LogInvalidConfigBoundary and returns vkey 0; `configKey`/`fallbackName` name
// the config key and its documented default so the warning matches what the
// caller does next (the mandatory start_stop hotkey, for example, falls back
// to F9).
AppConfig::HotkeyConfig ParseHotkey(const std::string& val, const char* configKey = "hotkey",
                                    const char* fallbackName = "none");
