// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The [Logging], [Diagnostics], [Performance], [AudioSync] and [Injection] sections of the settings schema:
// the process-wide switches of a role. Owner: config_load_core.cpp (LoadCoreSettings, the logging, priority and
// A/V sync keys) and config_load_whitelist.cpp (the line-oriented compatibility lists).
#include "common/config/config_schema_entries.h"
#include "common/config/config_schema_internal.h"
#include "common/config/config_defaults.h"

namespace ce::config::detail {
namespace {

using namespace ce::config::defaults;

constexpr const char* kLogLevelValues[] = {"off", "error", "warn", "info", "debug", "trace"};
constexpr const char* kPriorityValues[] = {"idle", "below_normal", "normal", "above_normal", "high", "realtime"};
// A GPU scheduling priority can additionally stand down (off) or follow the GPU driver's own policy (auto).
constexpr const char* kGpuSchedulingPriorityValues[] = {"auto", "off", "idle", "below_normal", "normal",
                                                        "above_normal", "high", "realtime"};
constexpr const char* kVideoMemoryReservationValues[] = {"off", "mandatory", "full"};

}  // namespace

std::vector<SchemaEntry> BuildAppSchema() {
    std::vector<SchemaEntry> entries;
    const uint32_t live = kProfileOverridable | kAppliesLive;

    // ---- [Logging] ----
    // A missing or empty log_level parses as trace; the [General] spelling stays readable.
    entries.push_back(WithAliases(Enum("Logging", "log_level", kLoggingLogLevel, kLogLevelValues, live),
                                  "General.log_level"));
    // The two legacy switches of [General]. They replace the log level whenever they carry a value, so a page
    // leaves them alone unless it edits an older file on purpose.
    entries.push_back(Bool("General", "debug_logging", kGeneralDebugLogging));
    entries.push_back(Bool("General", "perf_metrics_logging", kGeneralPerfMetricsLogging));
    // Only a safe relative subfolder beneath logs is accepted; an absolute or parent-traversing value is
    // ignored.
    entries.push_back(WithAliases(Path("Logging", "crash_dump_dir", kLoggingCrashDumpDir), "General.crash_dump_dir"));

    // ---- [Diagnostics]: troubleshooting switches, off by default ----
    entries.push_back(
        WithAliases(Bool("Diagnostics", "wgc_skip_split_device_flush", kDiagnosticsWgcSkipSplitDeviceFlush),
                    "General.wgc_skip_split_device_flush"));
    // With trace logging, record the display pipeline in the elevation service and save stall episodes.
    entries.push_back(Bool("Diagnostics", "display_stall_trace", kDiagnosticsDisplayStallTrace));
    entries.push_back(WithAliases(
        Enum("Diagnostics", "wgc_video_memory_reservation", kDiagnosticsWgcVideoMemoryReservation,
             kVideoMemoryReservationValues),
        "General.wgc_video_memory_reservation"));
    // The observer switches are grouped here but keep their [Overlay] spelling readable, because a profile
    // that tunes the overlay is where they were first documented.
    entries.push_back(WithAliases(Bool("Diagnostics", "overlay_observer_only", kDiagnosticsOverlayObserverOnly),
                                  "Overlay.observer_only"));
    entries.push_back(
        WithAliases(Bool("Diagnostics", "overlay_observer_policy_only", kDiagnosticsOverlayObserverPolicyOnly),
                    "Overlay.observer_policy_only"));
    entries.push_back(WithAliases(
        Bool("Diagnostics", "overlay_observer_startup_present_only",
             kDiagnosticsOverlayObserverStartupPresentOnly),
        "Overlay.observer_startup_present_only"));
    entries.push_back(WithAliases(Bool("Diagnostics", "dx12_focus_analysis", kDiagnosticsDx12FocusAnalysis),
                                  "Overlay.dx12_focus_analysis"));

    // ---- [Performance] ----
    entries.push_back(Enum("Performance", "process_priority", kPerformanceProcessPriority, kPriorityValues, live));
    entries.push_back(Int("Performance", "gpu_priority", kPerformanceGpuPriority, kPerformanceGpuPriorityMin,
                          kPerformanceGpuPriorityMax, live));
    entries.push_back(Enum("Performance", "gpu_scheduling_priority", kPerformanceGpuSchedulingPriority,
                           kGpuSchedulingPriorityValues, live));

    // ---- [AudioSync]: the two latency domains ----
    // A manual render-endpoint latency above 0 takes precedence over the self-measurement.
    entries.push_back(WithAliases(
        Float("AudioSync", "audio_capture_latency_ms", kAudioSyncCaptureLatencyMs, nullptr, nullptr, live),
        "General.audio_capture_latency_ms"));
    // Input devices have their own latency and never inherit the render endpoint's.
    entries.push_back(WithAliases(
        Float("AudioSync", "mic_capture_latency_ms", kAudioSyncMicCaptureLatencyMs, nullptr, nullptr, live),
        "General.mic_capture_latency_ms"));
    entries.push_back(WithAliases(Bool("AudioSync", "audio_latency_autodetect", kAudioSyncLatencyAutodetect, live),
                                  "General.audio_latency_autodetect"));
    entries.push_back(WithAliases(
        Bool("AudioSync", "screen_grab_queue_compensation", kAudioSyncScreenGrabQueueCompensation, live),
        "General.screen_grab_queue_compensation"));

    // ---- [Injection]: the compatibility lists a canonical [Profile.*] has replaced ----
    // The whitelist pass reads these as lines and sections of their own, so a profile cannot override them.
    entries.push_back(List("Injection", "whitelist", kInjectionList, kGlobalOnly | kAntiCheatSensitive));
    entries.push_back(WithAliases(List("Injection", "overlay_whitelist", kInjectionList,
                                       kGlobalOnly | kAntiCheatSensitive),
                                  "overlay-whitelist"));
    // auto, storefronts or off: whether the injector also starts inside a launcher process.
    entries.push_back(
        List("Injection", "startup_creator_hosts", kStartupCreatorHosts, kGlobalOnly | kAntiCheatSensitive));

    return entries;
}

}  // namespace ce::config::detail
