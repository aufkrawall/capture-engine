#pragma once

// Out-of-line FpsLimiter member definitions. Included by fps_limiter.h
// after the class body; kept inline so the hot path is unchanged.

#include "hook/pacing/fps_limiter.h"

struct FpsLimiterTraceFileState {
    HANDLE file = INVALID_HANDLE_VALUE;
    char path[MAX_PATH] = {0};
    std::mutex mutex;
    ~FpsLimiterTraceFileState() {
        if (file != INVALID_HANDLE_VALUE) {
            CloseHandle(file);
        }
    }
};

inline FpsLimiterTraceFileState& GetFpsLimiterTraceFileState() {
    static FpsLimiterTraceFileState state;
    return state;
}

inline bool FpsLimiter::TraceLog(const char* fmt, ...) {
    if (!HookDebugLoggingEnabled())
        return false;
    if (traceLogCount_ >= 200)
        return false;
    traceLogCount_++;
    // The cadence stats line alone ran to ~480 characters (session 20261019_164020), the old limit.
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    int msgLen = vsnprintf(buf, sizeof(buf) - 32, fmt, args);
    va_end(args);
    if (msgLen <= 0)
        return false;

    SYSTEMTIME st;
    GetLocalTime(&st);
    char line[1120];
    // The 200th line also says the file is full, so its silence afterwards is not mistaken for a stall.
    int len = snprintf(line, sizeof(line) - 1, "[%02u:%02u:%02u.%03u] %s\n%s", st.wHour, st.wMinute, st.wSecond,
                       st.wMilliseconds, buf,
                       traceLogCount_ == 200 ? "[trace cap of 200 lines reached; limiter stats continue in hook_debug.log]\n"
                                             : "");
    if (len <= 0)
        return false;
    len = (std::min)(len, static_cast<int>(sizeof(line) - 1));
    FpsLimiterTraceFileState& s_TraceState = GetFpsLimiterTraceFileState();

    std::unique_lock<std::mutex> lock(s_TraceState.mutex, std::defer_lock);
    if (!lock.try_lock())
        return false;  // Drop trace if another thread is writing; never stall Present

    if (s_TraceState.path[0] == '\0') {
        BuildLogFilePathForModuleAddress((const void*)this, "fps_limiter_trace.log", s_TraceState.path,
                                         sizeof(s_TraceState.path));
    }
    if (s_TraceState.path[0] == '\0')
        return false;

    if (s_TraceState.file == INVALID_HANDLE_VALUE) {
        s_TraceState.file = CreateFileA(s_TraceState.path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                        nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (s_TraceState.file == INVALID_HANDLE_VALUE)
            return false;
    }

    DWORD written = 0;
    if (!WriteFile(s_TraceState.file, line, static_cast<DWORD>(len), &written, nullptr) ||
        written != static_cast<DWORD>(len)) {
        CloseHandle(s_TraceState.file);
        s_TraceState.file = INVALID_HANDLE_VALUE;
        return false;
    }
    return true;
}

inline void FpsLimiter::ResetTraceLogPath() {
    FpsLimiterTraceFileState& s_TraceState = GetFpsLimiterTraceFileState();
    std::lock_guard<std::mutex> lock(s_TraceState.mutex);
    if (s_TraceState.file != INVALID_HANDLE_VALUE) {
        CloseHandle(s_TraceState.file);
        s_TraceState.file = INVALID_HANDLE_VALUE;
    }
    s_TraceState.path[0] = '\0';
}

inline void FpsLimiter::Shutdown() {
    {
        std::lock_guard<std::mutex> lock(timerStateMutex_);
        if (highResTimer) {
            CancelWaitableTimer(highResTimer);
            CloseHandle(highResTimer);
            highResTimer = NULL;
        }
        if (timerResolutionSet) {
            if (s_TimerResolutionRefCount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                timeEndPeriod(1);
            }
            timerResolutionSet = false;
        }
        highResTimerFailed = false;
    }
    loggedInactive_ = false;
    loggedNoEvent_ = false;
    loggedActive_ = false;
    missedFrames = 0;
    // CRITICAL FIX: Reset per-instance log counters on shutdown
    timeoutLogCount_ = 0;
    targetLogCount_ = 0;
    targetHitLogCount_ = 0;
    lastTargetFps_ = 0;
    lastUsedCaptureSync_ = false;
    lastEffectiveMode_ = LimiterModeValues::kAuto;
    lastLoggedAutoDecision_ = UINT32_MAX;
    outputsSinceRuntimeInput_.store(ce::runtime_input_site_policy::kNoRuntimeInputSeen, std::memory_order_relaxed);
    runtimeOutputStreamIsFinal_.store(false, std::memory_order_relaxed);
    postPresentOwnerThreadId_.store(0, std::memory_order_relaxed);
    resolvedLimiterMode_.store(LimiterModeValues::kAuto, std::memory_order_relaxed);
    lastCaptureOutputEquivalentFps_ = 0;
    lastGeneralConstraintFps_ = 0;
    lastCaptureSourceFinalOutput_ = false;
    lastApplyReturnQpc = 0;
    isActivelyLimiting_.store(false, std::memory_order_relaxed);
    injectFinalOutputCaptureAvailable_.store(false, std::memory_order_release);
    localTargetTime_ = 0;
    localIntervalFps_ = 0;
    localIntervalRemainder_ = 0;
    localFrameCount_ = 0;
    localStatsIntervalStart_ = 0;
    localStatsFrameCount_ = 0;
    localStatsWaitedFrames_ = 0;
    localStatsLateFrames_ = 0;
    localStatsResetFrames_ = 0;
    localStatsSkippedGridSlots_ = 0;
    localStatsLateUsSum_ = 0;
    localStatsMaxLateUs_ = 0;
    localStatsPreWaitSubmits_ = 0;
    localStatsPreWaitSubmitUsMax_ = 0;
    smartWaitWindow_ = {};
    nativeApiRecheckCounter_ = 0;
    reflexDeviceProvided_ = false;
    reflexNativeSleepActive_ = false;
    reflexSleepBaselineCount_ = 0;
    reflexRecentPresentGap_ = false;
    {
        std::lock_guard<std::mutex> admissionLock(admissionMutex_);
        groupAdmission_.Reset();
        interposerGroups_.Reset();
        lastAdmissionKey_ = 0;
    }
    interposerSchedule_.Clear();
    interposerOutputWindow_ = {};
    boundaryCallbackCount_.store(0, std::memory_order_relaxed);
    pacedGroupCount_.store(0, std::memory_order_relaxed);
    generatedSlotPassCount_.store(0, std::memory_order_relaxed);
    groupAdmissionResetCount_.store(0, std::memory_order_relaxed);
    statsSnapshotBoundaryCallbacks_ = 0;
    statsSnapshotPacedGroups_ = 0;
    statsSnapshotGeneratedPasses_ = 0;
    statsSnapshotGroupResets_ = 0;
    statsSnapshotConcurrentSkips_ = 0;
    lastCadenceTargetFps_ = 0;
    lastCadenceScale_ = 1;
    // The device goes first, the interval after. ResetReflexNativePacingState() clears the interval
    // through SetTargetFps(0), which hands lastDevice_ to NvAPI_D3D_SetSleepMode, and every other
    // reader of that pointer runs on a present thread right after the limiter stage supplied the
    // live device of a swapchain in front of it. This one does not: detach follows a device-removed
    // recovery, a mode change, or a game that has already torn its device down, and nothing here
    // holds a reference to it. Detached first, the clear degrades to bookkeeping instead of a driver
    // call on a pointer nothing owns, and that is the right trade: an interval left on a dead device
    // costs a stale cap the game's own recovery replaces, while SetSleepMode on a freed device is
    // invalid usage.
    g_ReflexLimiter.DetachDevice();
    ResetReflexNativePacingState();
    nativePacingBackend_ = {};
    g_ReflexLimiter.Shutdown();
}

inline void FpsLimiter::RecordTimerOvershoot(int64_t overshootUs) {
    timerOvershootUs_[timerOvershootCursor_] = std::clamp<int64_t>(overshootUs, 0, 2000);
    timerOvershootCursor_ = (timerOvershootCursor_ + 1) % timerOvershootUs_.size();
    if (timerOvershootSampleCount_ < timerOvershootUs_.size()) {
        ++timerOvershootSampleCount_;
    }

    std::array<int64_t, 256> samples = timerOvershootUs_;
    const size_t p99Index = ce::fps_limiter_policy::SmartWaitP99Index(timerOvershootSampleCount_);
    std::nth_element(samples.begin(), samples.begin() + static_cast<std::ptrdiff_t>(p99Index),
                     samples.begin() + static_cast<std::ptrdiff_t>(timerOvershootSampleCount_));
    adaptiveFineMarginUs_ = ce::fps_limiter_policy::ResolveSmartWaitFineMarginUs(samples[p99Index]);
}

inline void FpsLimiter::ResetReflexNativePacingState() {
    if (reflexLimiterActive_ || reflexNativeSleepActive_ || g_ReflexLimiter.GetTargetIntervalUs() != 0) {
        g_ReflexLimiter.SetTargetFps(0);
        g_ReflexLimiter.DisableHybridPacing();
    }
    g_ReflexLimiter.SetManualLimiterConfiguredOrActive(false);
    reflexLimiterActive_ = false;
    reflexNativeSleepActive_ = false;
    reflexPostPresentCadencePending_ = false;
    reflexPostPresentTargetFps_ = 0;
    reflexPostPresentCaptureSync_ = false;
    reflexPostPresentPushOk_ = false;
    reflexPostPresentDeviceReady_ = false;
    reflexPostPresentRecentGap_ = false;
    reflexPostPresentSkipSleep_ = false;
    reflexPostPresentArmedLogged_ = false;
    if ((externalNativeTargetFps_ != 0 || externalNativePostPresentPending_) && nativePacingBackend_.context &&
        nativePacingBackend_.clear) {
        nativePacingBackend_.clear(nativePacingBackend_.context);
    }
    externalNativePostPresentPending_ = false;
    externalNativeTargetFps_ = 0;
    externalNativeLoggedSuccess_ = false;
    ResetReflexSleepProgress();
    reflexLoggedSuccess_ = false;
}
