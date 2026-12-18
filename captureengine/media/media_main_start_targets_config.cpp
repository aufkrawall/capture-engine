#include "media_main_internal.h"
#include "program_output.h"
#include "profile_window_policy.h"

#include "common/config/live_stream_config.h"

void MediaProcessSession::selectSessionOutput(bool stream) {
    if (stream == streamOutput)
        return;
    streamOutput = stream;
    LogInfo("[Media] Session output changed to %s", stream ? "live stream" : "recording");
    refreshActiveConfig(true);
}

std::string MediaProcessSession::refreshActiveConfig(bool forceReload, HWND targetWindow, uint32_t confirmedPid,
                                                     const std::string& confirmedProcessName,
                                                     const std::string& confirmedProcessPath,
                                                     const WhitelistEntry* selectedWindowTarget) {
    uint32_t sourcePid = 0;
    std::string processName;
    std::string processPath;
    if (MediaState().pSharedMem) {
        sourcePid = MediaState().pSharedMem->GetSourcePid();
        if (sourcePid != 0) {
            const ce::process::ProcessIdentityResult identity = GetProcessIdentityFromPID(sourcePid);
            processName = identity.imageName;
            processPath = identity.imagePath;
            if (processName.empty() && sourcePid == activeConfigSourcePid) {
                processName = activeConfigProcessName;
                processPath = activeConfigProcessPath;
            }
        }
    }
    if (sourcePid == 0) {
        HWND resolvedWindow = targetWindow;
        if (!resolvedWindow && currentCapturedWindow && IsWindow(currentCapturedWindow))
            resolvedWindow = currentCapturedWindow;
        if (resolvedWindow) {
            DWORD resolvedPid = 0;
            GetWindowThreadProcessId(resolvedWindow, &resolvedPid);
            sourcePid = resolvedPid;
        }
        if (sourcePid != 0) {
            if (sourcePid == confirmedPid && !confirmedProcessName.empty()) {
                processName = confirmedProcessName;
                processPath = confirmedProcessPath;
            } else {
                const ce::process::ProcessIdentityResult identity = GetProcessIdentityFromPID(sourcePid);
                processName = identity.imageName;
                processPath = identity.imagePath;
            }
            if (processName.empty() && sourcePid == activeConfigSourcePid) {
                processName = activeConfigProcessName;
                processPath = activeConfigProcessPath;
            }
        }
    }
    if (sourcePid == 0 && MediaState().recording && activeConfigSourcePid != 0) {
        sourcePid = activeConfigSourcePid;
        processName = activeConfigProcessName;
        processPath = activeConfigProcessPath;
    }

    if (!forceReload && !selectedWindowTarget && sourcePid == activeConfigSourcePid &&
        processName == activeConfigProcessName && processPath == activeConfigProcessPath) {
        return processName;
    }

    AppConfig resolvedConfig;
    LoadConfig(configPath, resolvedConfig);
    if (!processName.empty()) {
        LoadConfig(configPath, resolvedConfig, processName, nullptr, processPath);
    }
    if (selectedWindowTarget) {
        ce::profile_window::ApplyRecordingOutputProfile(
            resolvedConfig, *selectedWindowTarget, ProcessTargetIdentity{processName, processPath});
    }
    // After every profile choice: the stream takes its destination and limits from the profile that applies here.
    if (streamOutput) {
        std::string error;
        if (!ce::live_stream::SelectStreamOutput(resolvedConfig, &error))
            LogError("[LiveStream] No stream can start from the active settings: %s", error.c_str());
    }
    // Normalize runtime-only sync state before comparing with the active config. Otherwise a
    // config.ini reload with no real media changes would compare file defaults (usually 0 ms)
    // against the active auto-detected render latency and reload unnecessarily.
    // A profile can name an output nobody has measured yet, and a program can have moved to another one.
    ce::media::FindProgramOutputs(resolvedConfig.audioSources);
    if (!MediaState().recording.load(std::memory_order_acquire))
        MeasureRenderLatencies(resolvedConfig, mediaCacheDir, latencyChannel);
    ApplyAutoDetectedRenderLatencyToConfig(resolvedConfig);

    const bool mediaConfigChanged = !MediaEngineConfigEquals(config, resolvedConfig);
    if (config.activeProfile != resolvedConfig.activeProfile) {
        LogDebug("[MediaConfig] Recording output profile changed (sourcePid=%u named=%d mediaReload=%d)",
                 sourcePid, resolvedConfig.activeProfile.empty() ? 0 : 1, mediaConfigChanged ? 1 : 0);
    }

    config = std::move(resolvedConfig);
    if (roleContext.ownsProcess)
        Log_SetLevel(config.logLevel);
    activeConfigSourcePid = sourcePid;
    activeConfigProcessName = processName;
    activeConfigProcessPath = processPath;

    if (MediaState().recording && IsActiveScreenGrab())
        PublishMediaScreenGrabTarget(activeConfigSourcePid, d3dDevice, true, "active profile refresh");

    ApplyMediaPrioritySettings(config);
    if (d3dDevice) {
        ApplyMediaGpuSchedulingPriorityForDevice(config, d3dDevice);
    } else {
        ApplyMediaGpuSchedulingPriorityForSharedAdapter(config);
    }
    if (auto capture = MediaState().wgcCap.Read()) {
        applyWgcOptions(capture.get());
        capture->SetCaptureCursor(ce::capture_policy::ShouldUseNativeWgcCursorCapture(config.video.captureCursor));
    }
    if (mediaEngineReady) {
        ApplyMediaEngineLogging(IsDebugLoggingEnabled(config.logLevel));
        if (forceReload || mediaConfigChanged) {
            ce::mediaengine_api::MediaEngine_ReloadConfig(MediaState().engine, &config);
        }
        if (MediaState().pSharedMem || MediaState().pShmem) {
            ce::mediaengine_api::MediaEngine_SetSharedMem(MediaState().engine, MediaState().pSharedMem.get(),
                                                          MediaState().pShmem);
        }
    }
    return processName;
}
