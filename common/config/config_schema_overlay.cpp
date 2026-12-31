// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The [Overlay], [DesktopOverlay], [HardwareSensors], [FaceCamera] and [WindowHeartbeat] sections of the
// settings schema: everything drawn on top of the frame and the telemetry that feeds it. Owner:
// config_load_overlay.cpp (LoadOverlay), config_load_misc.cpp (LoadDesktopOverlayAndHotkeys),
// config_load_desktop_overlay.cpp (the per-profile overrides) and config_load_face_camera.cpp.
#include "common/config/config_schema_entries.h"
#include "common/config/config_schema_internal.h"
#include "common/config/config_defaults.h"

namespace ce::config::detail {
namespace {

using namespace ce::config::defaults;

// The values the injected overlay's own parsers accept; an unknown name falls back to the default.
constexpr const char* kOverlayPositionValues[] = {"TopLeft",    "TopCenter",   "TopRight",     "LeftCenter",
                                                  "RightCenter", "BottomLeft", "BottomCenter", "BottomRight"};
constexpr const char* kFrametimeSourceValues[] = {"display_change", "presentation"};
constexpr const char* kOverlayLayoutValues[] = {"hero", "list", "meters", "strip", "strip_vertical"};
constexpr const char* kSensorsModeValues[] = {"off", "auto", "on"};
constexpr const char* kSensorsBackendValues[] = {"auto", "native", "lhm"};
constexpr const char* kFaceCameraPositionValues[] = {"top_left", "top_center", "top_right", "center_left",
                                                     "center",   "center_right", "bottom_left", "bottom_center",
                                                     "bottom_right", "custom"};
constexpr const char* kFaceCameraShapeValues[] = {"rectangle", "rounded", "circle"};
constexpr const char* kFaceCameraCropValues[] = {"fill", "stretch"};

// The sensor selectors share one vocabulary: off, auto, a source that can read the value (hardware_sensor_source.h), or an
// exact LibreHardwareMonitor identifier.
void AppendSensorSelectors(std::vector<SchemaEntry>* entries, uint32_t flags) {
    for (const char* key : {"cpu_temperature", "gpu_temperature", "cpu_package_power", "gpu_package_power",
                            "gpu_fan", "cpu_core_clock", "gpu_core_clock", "gpu_memory_clock", "gpu_voltage"}) {
        entries->push_back(Text("HardwareSensors", key, kSensorsSelector, flags));
    }
    for (const char* key : {"gpu_hotspot_temperature", "gpu_memory_temperature"})
        entries->push_back(Text("HardwareSensors", key, kSensorsExtraSelector, flags));
}

}  // namespace

std::vector<SchemaEntry> BuildOverlaySchema() {
    std::vector<SchemaEntry> entries;
    const uint32_t live = kProfileOverridable | kAppliesLive;

    // ---- [Overlay]: the injected overlay ----
    entries.push_back(Bool("Overlay", "enabled", kOverlayEnabled, live));
    entries.push_back(Bool("Overlay", "capture_include_overlay", kOverlayCaptureIncludeOverlay, live));
    entries.push_back(Bool("Overlay", "screenshot_include_overlay", kOverlayScreenshotIncludeOverlay, live));
    // false moves the capture to the frame's first third-party overlay draw instead of the Present site.
    entries.push_back(
        Bool("Overlay", "capture_include_third_party_overlays", kOverlayCaptureIncludeThirdPartyOverlays, live));
    entries.push_back(Bool("Overlay", "screenshot_include_third_party_overlays",
                           kOverlayScreenshotIncludeThirdPartyOverlays, live));
    entries.push_back(Enum("Overlay", "position", kOverlayPosition, kOverlayPositionValues, live));
    entries.push_back(Int("Overlay", "padding", kOverlayPadding, kOverlayPaddingMin, kOverlayPaddingMax, live));
    entries.push_back(Bool("Overlay", "show_fps", kOverlayShowFps, live));
    entries.push_back(Bool("Overlay", "show_frametime", kOverlayShowFrametime, live));
    // display_change follows the display's own cadence, which includes generated output and variable refresh;
    // presentation keeps the application's own presentation timing.
    entries.push_back(Enum("Overlay", "frametime_source", kOverlayFrametimeSource, kFrametimeSourceValues, live));
    entries.push_back(Bool("Overlay", "show_cpu", kOverlayShowCpu, live));
    entries.push_back(Bool("Overlay", "show_gpu", kOverlayShowGpu, live));
    entries.push_back(Bool("Overlay", "show_ram", kOverlayShowRam, live));
    entries.push_back(Bool("Overlay", "show_vram", kOverlayShowVram, live));
    entries.push_back(Bool("Overlay", "show_recording", kOverlayShowRecording, live));
    entries.push_back(Bool("Overlay", "warn_not_recording", kOverlayWarnNotRecording, live));
    entries.push_back(Bool("Overlay", "show_fg", kOverlayShowFg, live));
    entries.push_back(Bool("Overlay", "show_system_latency", kOverlayShowSystemLatency, live));
    entries.push_back(Enum("Overlay", "layout", kOverlayLayout, kOverlayLayoutValues, live));
    // Font family, weight, scale and text outline thickness reload live while a game runs.
    // auto (or empty) is Bahnschrift SemiBold with its fallbacks; a name that does not fit 63 bytes is refused
    // rather than truncated.
    entries.push_back(Text("Overlay", "font", kOverlayFont, live));
    // auto, or a weight from 100 through 900.
    entries.push_back(Text("Overlay", "font_weight", kOverlayFontWeight, live));
    entries.push_back(Int("Overlay", "scale", kOverlayScale, kOverlayScaleMin, kOverlayScaleMax, live));
    entries.push_back(Float("Overlay", "rounded_corners", kOverlayRoundedCorners, kOverlayRoundedCornersMin,
                            kOverlayRoundedCornersMax, live));
    // Colours are exactly six RGB hex digits with an optional leading '#'. The four hardware names and the three load
    // steps also take auto, which keeps the overlay's own scheme.
    entries.push_back(Text("Overlay", "bg_color", kOverlayBgColor, live));
    entries.push_back(Float("Overlay", "bg_alpha", kOverlayBgAlpha, kOverlayBgAlphaMin, kOverlayBgAlphaMax, live));
    entries.push_back(Text("Overlay", "fps_color", kOverlayFpsColor, live));
    entries.push_back(Text("Overlay", "cpu_color", kOverlayCpuColor, live));
    entries.push_back(Text("Overlay", "gpu_color", kOverlayGpuColor, live));
    entries.push_back(Text("Overlay", "ram_color", kOverlayRamColor, live));
    entries.push_back(Text("Overlay", "vram_color", kOverlayVramColor, live));
    entries.push_back(Text("Overlay", "frametime_color", kOverlayFrametimeColor, live));
    entries.push_back(Text("Overlay", "text_color", kOverlayTextColor, live));
    entries.push_back(Bool("Overlay", "text_outline", kOverlayTextOutline, live));
    entries.push_back(Text("Overlay", "text_outline_color", kOverlayTextOutlineColor, live));
    // Drawn into the font's own texture and reloaded live on change.
    entries.push_back(Float("Overlay", "text_outline_thickness", kOverlayTextOutlineThickness,
                            kOverlayTextOutlineThicknessMin, kOverlayTextOutlineThicknessMax, live));
    entries.push_back(Text("Overlay", "load_color_low", kOverlayLoadColorLow, live));
    entries.push_back(Text("Overlay", "load_color_med", kOverlayLoadColorMed, live));
    entries.push_back(Text("Overlay", "load_color_high", kOverlayLoadColorHigh, live));
    entries.push_back(Int("Overlay", "text_update_interval", kOverlayTextUpdateInterval,
                          kOverlayTextUpdateIntervalMin, kOverlayTextUpdateIntervalMax, live));
    // auto, or a manual paper-white level from 1 through 10000 nits.
    entries.push_back(Text("Overlay", "hdr_paper_white", kOverlayHdrPaperWhite, live));
    // The injected D3D12 overlay's DIRECT queue priority. The name says "copy" for compatibility, and the
    // loader still reads the older [Performance] location.
    entries.push_back(WithAliases(Text("Overlay", "copy_queue_priority", kCopyQueuePriority, live),
                                  "Performance.copy_queue_priority"));

    // ---- [DesktopOverlay]: the screen-corner indicator, with [pseudo-overlay] as its legacy section ----
    entries.push_back(
        WithAliases(Bool("DesktopOverlay", "enabled", kDesktopOverlayEnabled, live), "pseudo-overlay.enabled"));
    entries.push_back(WithAliases(
        Int("DesktopOverlay", "size", kDesktopOverlaySize, kDesktopOverlaySizeMin, kDesktopOverlaySizeMax, live),
        "pseudo-overlay.size"));
    entries.push_back(WithAliases(
        Int("DesktopOverlay", "pad", kDesktopOverlayPad, kDesktopOverlayPadMin, kDesktopOverlayPadMax, live),
        "pseudo-overlay.pad"));
    // 0..3 place the indicator in the corners; mode 0 is the information dot, 2 is warnings only.
    entries.push_back(WithAliases(
        Int("DesktopOverlay", "pos", kDesktopOverlayPos, kDesktopOverlayPosMin, kDesktopOverlayPosMax, live),
        "pseudo-overlay.pos"));
    entries.push_back(WithAliases(
        Int("DesktopOverlay", "mode", kDesktopOverlayMode, kDesktopOverlayModeMin, kDesktopOverlayModeMax, live),
        "pseudo-overlay.mode"));
    entries.push_back(WithAliases(Bool("DesktopOverlay", "always_render", kDesktopOverlayAlwaysRender, live),
                                  "pseudo-overlay.always_render"));
    entries.push_back(WithAliases(Bool("DesktopOverlay", "always_render_only_when_game",
                                       kDesktopOverlayAlwaysRenderOnlyWhenGame, live),
                                  "pseudo-overlay.always_render_only_when_game"));
    entries.push_back(WithAliases(Bool("DesktopOverlay", "show_encoder_overload_warnings",
                                       kDesktopOverlayShowEncoderOverloadWarnings, live),
                                  "pseudo-overlay.show_encoder_overload_warnings"));
    entries.push_back(WithAliases(Bool("DesktopOverlay", "coexist_with_inject", kDesktopOverlayCoexistWithInject, live),
                                  "pseudo-overlay.coexist_with_inject"));
    entries.push_back(WithAliases(Int("DesktopOverlay", "foreground_acquire_grace_ms",
                                      kDesktopOverlayForegroundAcquireGraceMs,
                                      kDesktopOverlayForegroundAcquireGraceMsMin,
                                      kDesktopOverlayForegroundAcquireGraceMsMax, live),
                                  "pseudo-overlay.foreground_acquire_grace_ms"));
    // A pipe-delimited compatibility list for unprofiled processes; a video profile is a warning target by
    // itself, so a fresh config needs none.
    entries.push_back(WithAliases(List("DesktopOverlay", "process_list", kDesktopOverlayProcessList, live),
                                  "pseudo-overlay.process_list"));

    // ---- [HardwareSensors] ----
    entries.push_back(Enum("HardwareSensors", "enabled", kSensorsEnabled, kSensorsModeValues, live));
    entries.push_back(Int("HardwareSensors", "poll_interval_ms", kSensorsPollIntervalMs,
                          kSensorsPollIntervalMsMin, kSensorsPollIntervalMsMax, live));
    // auto reads a single NVIDIA GPU's values and the CPU clocks natively and hands the rest to the bridge.
    entries.push_back(Enum("HardwareSensors", "backend", kSensorsBackend, kSensorsBackendValues, live));
    AppendSensorSelectors(&entries, live);

    // ---- [WindowHeartbeat]: presentation-stall recovery for a background target ----
    entries.push_back(Bool("WindowHeartbeat", "enabled", kWindowHeartbeatEnabled));

    // ---- [FaceCamera]: the camera picture-in-picture layer ----
    const uint32_t faceCamera = kProfileOverridable | kAppliesLive;
    entries.push_back(Bool("FaceCamera", "enabled", kFaceCameraEnabled, faceCamera));
    // default selects the first Windows video-capture device; otherwise an exact friendly name or symbolic id.
    entries.push_back(Text("FaceCamera", "device", kFaceCameraDevice, faceCamera));
    // auto leaves the native mode unconstrained; a WxH pair requests the closest native mode.
    entries.push_back(Text("FaceCamera", "resolution", kFaceCameraResolution, faceCamera));
    entries.push_back(
        Int("FaceCamera", "fps", kFaceCameraFps, kFaceCameraFpsMin, kFaceCameraFpsMax, faceCamera));
    entries.push_back(
        Enum("FaceCamera", "position", kFaceCameraPosition, kFaceCameraPositionValues, faceCamera));
    entries.push_back(Enum("FaceCamera", "shape", kFaceCameraShape, kFaceCameraShapeValues, faceCamera));
    entries.push_back(Enum("FaceCamera", "crop", kFaceCameraCrop, kFaceCameraCropValues, faceCamera));
    entries.push_back(Float("FaceCamera", "width_percent", kFaceCameraWidthPercent, kFaceCameraWidthPercentMin,
                            kFaceCameraWidthPercentMax, faceCamera));
    entries.push_back(Float("FaceCamera", "margin_percent", kFaceCameraMarginPercent, kFaceCameraMarginPercentMin,
                            kFaceCameraMarginPercentMax, faceCamera));
    // Only read for a custom position, where they place the camera from 0 (left/top) to 100.
    entries.push_back(Float("FaceCamera", "x_percent", kFaceCameraXPercent, kFaceCameraPercentMin,
                            kFaceCameraPercentMax, faceCamera));
    entries.push_back(Float("FaceCamera", "y_percent", kFaceCameraYPercent, kFaceCameraPercentMin,
                            kFaceCameraPercentMax, faceCamera));
    entries.push_back(Float("FaceCamera", "corner_radius_percent", kFaceCameraCornerRadiusPercent,
                            kFaceCameraPercentMin, kFaceCameraCornerRadiusPercentMax, faceCamera));
    entries.push_back(Float("FaceCamera", "opacity_percent", kFaceCameraOpacityPercent, kFaceCameraPercentMin,
                            kFaceCameraPercentMax, faceCamera));
    entries.push_back(Float("FaceCamera", "border_width_percent", kFaceCameraBorderWidthPercent,
                            kFaceCameraBorderWidthPercentMin, kFaceCameraBorderWidthPercentMax, faceCamera));
    // Six hex digits with an optional leading '#', unlike the overlay palette's digit-only form.
    entries.push_back(Text("FaceCamera", "border_color", kFaceCameraBorderColor, faceCamera));
    entries.push_back(Bool("FaceCamera", "mirror", kFaceCameraMirror, faceCamera));
    // Hide a frozen camera after this many milliseconds; 0 keeps the last frame.
    entries.push_back(Int("FaceCamera", "stale_timeout_ms", kFaceCameraStaleTimeoutMs,
                          kFaceCameraStaleTimeoutMsMin, kFaceCameraStaleTimeoutMsMax, faceCamera));

    return entries;
}

}  // namespace ce::config::detail
