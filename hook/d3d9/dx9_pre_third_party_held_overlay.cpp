#include "dx9_pre_third_party_capture.h"

#include "dx9_hook_internal.h"

#include "common/logging/log_meter.h"
#include "hook/runtime/hook_clock.h"

// CE's own overlay on the clean snapshot a third-party overlay's BeginScene held
// (PlanBeginSceneHold): the mirror scope DrawDX9Overlay opens, and the Present
// site's read of the snapshot once CE's overlay is on it. Also the screenshot
// readback from an explicit surface that both reads share.

namespace ce::dx9_pre_third_party {

namespace {

// The read deferred to CE's overlay pass in a scene nested in the original
// Present. The render thread's own: the Present detour sets it, the nested
// EndScene and the end of that Present run it.
thread_local bool t_videoDeferred = false;
thread_local uint64_t t_screenshotDeferred = 0;

}  // namespace

bool CaptureScreenshotFromSurface(IDirect3DDevice9* device, SharedMemoryLayout* sharedMemory,
                                  IDirect3DSurface9* source, uint64_t requestId) {
    if (!device || !sharedMemory || !source || requestId == 0)
        return false;

    bool queued = false;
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
    targets.Add(reinterpret_cast<uintptr_t>(snapshot));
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
    t_videoDeferred = t_videoDeferred || video;
    if (screenshotRequestId != 0)
        t_screenshotDeferred = screenshotRequestId;
}

bool HeldSnapshotReadDeferred() {
    return t_videoDeferred || t_screenshotDeferred != 0;
}

void RunDeferredHeldSnapshotRead(IDirect3DDevice9* device, SharedMemoryLayout* sharedMemory, bool afterCeOverlay) {
    if (!HeldSnapshotReadDeferred())
        return;
    const bool video = t_videoDeferred;
    const uint64_t screenshotRequestId = t_screenshotDeferred;
    t_videoDeferred = false;
    t_screenshotDeferred = 0;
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
