#include "recording_progress_watch.h"

#include "media_main_internal.h"

#include "common/crash/crash_dump_policy.h"
#include "common/crash/crash_handler.h"

RecordingProgressWatch::Event RecordingProgressWatch::Observe(uint64_t nowMs, bool expected, uint32_t encodedFrames) {
    if (!expected) {
        *this = {};
        return Event::None;
    }
    if (!watching_) {
        watching_ = true;
        encodedFrames_ = encodedFrames;
        lastProgressMs_ = nowMs;
        return Event::None;
    }
    stillMs_ = nowMs - lastProgressMs_;
    if (encodedFrames != encodedFrames_) {
        encodedFrames_ = encodedFrames;
        lastProgressMs_ = nowMs;
        const bool resumed = stalled_;
        stalled_ = false;
        return resumed ? Event::Resumed : Event::None;
    }
    if (stalled_ || stillMs_ < kStalledMs)
        return Event::None;
    stalled_ = true;
    return Event::Stalled;
}

void WatchRecordingProgress(RecordingProgressWatch& watch) {
    uint32_t encodedFrames = 0;
    bool live = false;
    if (MediaState().pSharedMem) {
        encodedFrames = MediaState().pSharedMem->runtimeState.liveFramesEncoded.load(std::memory_order_acquire);
        live = encodedFrames > 0;  // the start has waits of its own
    }
    const bool expected = live && MediaState().recording.load(std::memory_order_acquire) &&
                          MediaState().encoderRunning.load(std::memory_order_acquire) &&
                          !MediaState().recordingUsesVfr.load(std::memory_order_acquire);
    const auto event = watch.Observe(GetTickCount64(), expected, encodedFrames);
    if (event == RecordingProgressWatch::Event::Resumed) {
        LogInfo("[RecordingProgress] Frames are encoded again after %llu ms (encoded=%u)",
                static_cast<unsigned long long>(watch.StillMs()), encodedFrames);
        return;
    }
    if (event != RecordingProgressWatch::Event::Stalled)
        return;
    const auto capture = MediaState().wgcCap.Load();
    LogError("[RecordingProgress] ERROR: no frame encoded for %llu ms although the recording is live (encoded=%u "
             "captured=%u queued=%zu): a recording thread stands still",
             static_cast<unsigned long long>(watch.StillMs()), encodedFrames,
             capture ? capture->GetInputFrameCount() : 0u, MediaState().frameQueue.Size());
    // A client's own process is not dumped, and one dump says it all.
    static std::atomic<bool> dumped{false};
    if (!MediaState().ownsProcess || dumped.exchange(true))
        return;
    const std::string name = "recording_stalled_" + std::to_string(GetCurrentProcessId()) + ".dmp";
    const bool written = WriteSupplementalCrashDump(name.c_str(), GetCurrentProcess(), GetCurrentProcessId(),
                                                    ce::crash_dump_policy::kQuickAssertDumpType);
    LogInfo("[RecordingProgress] Dump of the stalled threads: %s", written ? "written" : "failed");
}
