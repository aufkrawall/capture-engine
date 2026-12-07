#include "dx9_pre_third_party_capture.h"

#include "dx9_hook_internal.h"

#include <atomic>
#include <mutex>

#include "common/logging/log_meter.h"
#include "hook/runtime/hook_clock.h"

// CE's own overlay on the clean snapshot a third-party overlay's BeginScene held
// (PlanBeginSceneHold): the mirror scope DrawDX9Overlay opens, and the Present
// site's read of the snapshot once CE's overlay is on it. Also the screenshot
// readback from an explicit surface that both reads share.

namespace ce::dx9_pre_third_party {

namespace {

// The read deferred to CE's overlay pass in a scene nested in the original
// Present: the Present detour sets it, the nested EndScene and the end of that
// Present run it, all on the presenting thread. Keyed by that thread's id rather
// than kept in thread_local storage, whose per-thread template has a hard budget
// (tools/verify_pe_hardening.py); `g_deferredThread` is the lock-free fast path
// every Present and nested EndScene reads.
struct DeferredRead {
    DWORD thread = 0;
    bool video = false;
    uint64_t screenshotRequestId = 0;
};
std::mutex g_deferredMutex;
DeferredRead g_deferred;
std::atomic<DWORD> g_deferredThread{0};

bool DeferredOnThisThread() {
    return g_deferredThread.load(std::memory_order_relaxed) == GetCurrentThreadId();
}

DeferredRead TakeDeferredRead() {
    std::lock_guard<std::mutex> lock(g_deferredMutex);
    if (g_deferred.thread != GetCurrentThreadId())
        return DeferredRead{};
    const DeferredRead taken = g_deferred;
    g_deferred = DeferredRead{};
    g_deferredThread.store(0, std::memory_order_relaxed);
    return taken;
}

}  // namespace

bool CaptureScreenshotFromSurface(IDirect3DDevice9* device, SharedMemoryLayout* sharedMemory,
                                  IDirect3DSurface9* source, uint64_t requestId) {
    if (!device || !sharedMemory || !source || requestId == 0)
        return false;

    bool queued = false;
    // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - zero-initialized placeholder; GetDesc fills it
    D3DSURFACE_DESC sourceDesc = {};
    if (SUCCEEDED(source->GetDesc(&sourceDesc))) {
        IDirect3DSurface9* staging = nullptr;
        if (SUCCEEDED(device->CreateOffscreenPlainSurface(sourceDesc.Width, sourceDesc.Height, sourceDesc.Format,
                                                          D3DPOOL_SYSTEMMEM, &staging, nullptr))) {
            if (SUCCEEDED(device->GetRenderTargetData(source, staging))) {
                D3DLOCKED_RECT locked = {};
                if (SUCCEEDED(staging->LockRect(&locked, nullptr, D3DLOCK_READONLY))) {
                    if (locked.Pitch > 0) {
                        queued = QueueScreenshotPixels(sharedMemory, requestId,
                                                       static_cast<const uint8_t*>(locked.pBits), sourceDesc.Width,
                                                       sourceDesc.Height, static_cast<uint32_t>(locked.Pitch),
                                                       ScreenshotPixelFormat::BGRA8, ScreenshotColorEncoding::SRGB);
                    }
                    staging->UnlockRect();
                }
            }
            staging->Release();
        }
    }
    if (!queued) {
        CompleteScreenshotRequest(sharedMemory, requestId, ScreenshotRequestStatus::Failed, ERROR_READ_FAULT);
    }
    return queued;
}

CeOverlayMirrorScope::CeOverlayMirrorScope(IDirect3DDevice9* device) {
    bool awaits = false;
    IDirect3DSurface9* snapshot = AcquireHeldSnapshot(device, &awaits);
    if (!snapshot)
        return;
    if (!awaits) {
        snapshot->Release();
        return;
    }
    CustomOverlay::MirrorTargets targets;
    targets.AddHandle(snapshot);
    g_OverlayAdapter.SetMirrorRenderTargets(targets);
    mirror_ = snapshot;
}

CeOverlayMirrorScope::~CeOverlayMirrorScope() {
    if (!mirror_)
        return;
    g_OverlayAdapter.SetMirrorRenderTargets({});
    NoteCeOverlayMirrored();
    mirror_->Release();
}

bool HeldSnapshotAwaitsCeOverlay(IDirect3DDevice9* device) {
    bool awaits = false;
    IDirect3DSurface9* snapshot = AcquireHeldSnapshot(device, &awaits);
    if (snapshot)
        snapshot->Release();
    return awaits;
}

void DeferHeldSnapshotRead(bool video, uint64_t screenshotRequestId) {
    const DWORD self = GetCurrentThreadId();
    std::lock_guard<std::mutex> lock(g_deferredMutex);
    // Another thread's deferral belongs to a frame that ended without reading it.
    if (g_deferred.thread != self)
        g_deferred = DeferredRead{self, false, 0};
    g_deferred.video = g_deferred.video || video;
    if (screenshotRequestId != 0)
        g_deferred.screenshotRequestId = screenshotRequestId;
    g_deferredThread.store(self, std::memory_order_relaxed);
}

bool HeldSnapshotReadDeferred() {
    return DeferredOnThisThread();
}

void RunDeferredHeldSnapshotRead(IDirect3DDevice9* device, SharedMemoryLayout* sharedMemory, bool afterCeOverlay) {
    if (!DeferredOnThisThread())
        return;
    const DeferredRead deferred = TakeDeferredRead();
    const bool video = deferred.video;
    const uint64_t screenshotRequestId = deferred.screenshotRequestId;
    if (!video && screenshotRequestId == 0)
        return;
    bool awaits = false;
    IDirect3DSurface9* snapshot = AcquireHeldSnapshot(device, &awaits);
    if (video && snapshot && g_IPC && g_IPC->IsRecording() && dx9_hook_g_DX9Capture.initialized) {
        // Its cadence was decided at the overlay's BeginScene. Outside the Present
        // detour's timed capture window: the perf record adds it back.
        LARGE_INTEGER captureStart, captureEnd, frequency;
        ce::hook_clock::QueryCounter(&captureStart);
        dx9_hook_g_DX9Capture.CaptureFrame(device, snapshot);
        ce::hook_clock::QueryCounter(&captureEnd);
        QueryPerformanceFrequency(&frequency);
        dx9_hook_g_DX9Capture.captureCost.AddDeferredCapture(
            ((captureEnd.QuadPart - captureStart.QuadPart) * 1000000) / frequency.QuadPart);
    }
    if (screenshotRequestId != 0 && sharedMemory) {
        if (snapshot) {
            CaptureScreenshotFromSurface(device, sharedMemory, snapshot, screenshotRequestId);
        } else {
            CompleteScreenshotRequest(sharedMemory, screenshotRequestId, ScreenshotRequestStatus::Failed,
                                      ERROR_READ_FAULT);
        }
    }
    static ce::log_meter::ChangeGate gate;
    const auto verdict =
        gate.Observe(ce::log_meter::FieldKey(afterCeOverlay, awaits, snapshot != nullptr, video, screenshotRequestId != 0));
    if (verdict) {
        HookLogImportant("DX9: Held clean image read %s (video=%d screenshot=%d snapshot=%d ceOverlay=%d)%s",
                         afterCeOverlay ? "after CE's overlay pass in the nested scene"
                                        : "after Present - no overlay pass of CE's drew onto it",
                         video ? 1 : 0, screenshotRequestId != 0 ? 1 : 0, snapshot ? 1 : 0, awaits ? 0 : 1,
                         ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
    }
    if (snapshot)
        snapshot->Release();
}

}  // namespace ce::dx9_pre_third_party
