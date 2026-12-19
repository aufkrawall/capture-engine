#include "media_main_internal.h"

#include "background_close.h"
#include "media_gpu_priority_claims.h"

#include "common/crash/crash_dump_policy.h"
#include "common/crash/crash_handler.h"

namespace {

// How long the end of a media session waits for Windows to close its captures. Windows normally needs milliseconds,
// and nothing but a clean exit depends on it: the recording is complete and the engine is gone by then.
constexpr DWORD kCaptureCloseGraceMs = 5000;

// Where the closing thread is stuck, with the handles that name the process it waits for.
bool WriteStuckCloseDump() {
    const std::string name = "wgc_close_stuck_" + std::to_string(GetCurrentProcessId()) + ".dmp";
    return WriteSupplementalCrashDump(name.c_str(), GetCurrentProcess(), GetCurrentProcessId(),
                                      ce::crash_dump_policy::kRichFreezeDumpType);
}

}  // namespace

void MediaProcessSession::Shutdown() {
    if (auto capture = MediaState().wgcCap.LockExclusive()) {
        capture->StopCapture();
    }
    // WinRT/COM objects of the capture are released here, on this thread, not left to process exit.
    PublishWgcCapture(nullptr, "media role shutdown");
    if (d3dContext)
        d3dContext->Release();
    d3dContext = nullptr;
    d3dDevice = nullptr;

    // Shutdown media engine BEFORE unmapping shared memory to avoid use-after-free
    // (VideoEncoder::CleanupResources accesses pSharedMem during destruction)
    releaseMediaEngine();

    // Only safe once the engine is unloaded: the probe inside mediaengine.dll holds this view.
    if (latencyChannel) {
        ce::av_sync::UnmapInheritedLatencyChannel(latencyChannel);
        latencyChannel = nullptr;
    }

    // The finalization result was published when the recording stopped; the spawner holds the section,
    // so dropping this process's view loses nothing.
    ce::media_result::UnmapInheritedSlot(MediaState().resultSlot);
    MediaState().resultSlot = nullptr;

    // Release every remaining metadata/resource lease while the cross-process
    // mapping is still valid. Normal recording stop already does this, but the
    // process-exit path also covers partial startup failures and shutdowns that
    // occur before a recording becomes active.
    MediaState().frameQueue.Clear();
    ClearStandbyWgcHandoffFrame();
    ResetLastQueuedFrameCache();

    if (MediaState().injectFrameReadyEvent) {
        CloseHandle(MediaState().injectFrameReadyEvent);
        MediaState().injectFrameReadyEvent = NULL;
    }
    if (MediaState().injectCaptureShutdownEvent) {
        CloseHandle(MediaState().injectCaptureShutdownEvent);
        MediaState().injectCaptureShutdownEvent = NULL;
    }

    if (MediaState().pShmem)
        UnmapViewOfFile(MediaState().pShmem);
    if (MediaState().hMapShmem)
        CloseHandle(MediaState().hMapShmem);

    // The session's threads have joined: the view goes away with the mapping (and the detached copy, if any).
    MediaState().pSharedMem = nullptr;
    MediaState().detachedSharedMem.reset();
    if (MediaState().liveSharedMem) {
        UnmapViewOfFile(MediaState().liveSharedMem);
        MediaState().liveSharedMem = nullptr;
    }
    if (MediaState().hMapFile)
        CloseHandle(MediaState().hMapFile);

    // Both hosts give back what the session raised; a helper process does so just before it exits.
    RestoreMediaProcessPriority();
    RestoreMediaGpuSchedulingPriority();

    // Last, so a close that never returns holds up nothing. A client's own process is not dumped for it.
    ce::wgc::FinishCaptureCloses(ce::wgc::SystemCaptureClose(), kCaptureCloseGraceMs,
                                 roleContext.ownsProcess ? &WriteStuckCloseDump : nullptr);
    LogInfo("[Media] Process exiting");
}

