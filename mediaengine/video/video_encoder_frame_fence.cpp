#include "video_encoder_internal.h"

// The fence a captured frame names: its value says when the producer's GPU has finished writing the shared texture.
// A frame without a value or a handle needs none. A frame that names one is never read without it.

namespace {

// `handle` is this process's own duplicate and therefore valid. Its value says nothing about the producer's handle, and
// Windows hands the same value out again for the next duplicate, so a failure must not be remembered under it.
HRESULT OpenDuplicatedFence(ID3D11Device5* device, HANDLE handle, ID3D11Fence** fence) {
    try {
        return device->OpenSharedFence(handle, IID_PPV_ARGS(fence));
    } catch (...) {
        return E_FAIL;
    }
}

}  // namespace

// What was opened belongs to one producer process; another one's handles mean something else.
void VideoEncoder::AdoptSourceProcess(uint32_t sourcePid) {
    if (sourcePid == 0 || sourcePid == cachedSourcePid)
        return;
    for (int i = 0; i < SHARED_TEXTURE_SLOT_COUNT; i++) {
        if (cachedSharedTextures[i])
            cachedSharedTextures[i]->Release();
        cachedSharedTextures[i] = nullptr;
        cachedTextureHandles[i] = nullptr;
    }
    if (cachedD3D11Fence)
        cachedD3D11Fence->Release();
    cachedD3D11Fence = nullptr;
    cachedFenceHandle = nullptr;
    cachedSourcePid = sourcePid;
}

ID3D11Fence* VideoEncoder::OpenFrameFence(HANDLE fenceHandle, uint32_t sourcePid, HRESULT* result) {
    HandleFailureCache& failures = diagnostics.handleFailures;
    // A 32-bit producer publishes a 32-bit handle value; the second candidate is its other representation.
    const HANDLE candidates[] = {fenceHandle, NormalizeSourceHandleForWow64(fenceHandle, sourcePid)};
    const size_t count = candidates[1] != candidates[0] ? 2 : 1;
    ID3D11Fence* fence = nullptr;
    HRESULT& hr = *result;
    hr = E_FAIL;
    if (const ce::HandleGuard process(OpenProcess(PROCESS_DUP_HANDLE, FALSE, sourcePid)); process) {
        for (size_t i = 0; i < count; ++i) {
            ce::HandleGuard duplicate;
            if (!DuplicateHandle(process.get(), candidates[i], GetCurrentProcess(), duplicate.addressof(), 0, FALSE,
                                 DUPLICATE_SAME_ACCESS)) {
                hr = HRESULT_FROM_WIN32(GetLastError());
                continue;
            }
            hr = OpenDuplicatedFence(d3d11Device, duplicate.get(), &fence);
            if (SUCCEEDED(hr))
                return fence;
        }
    } else {
        hr = HRESULT_FROM_WIN32(GetLastError());
    }
    // The value as it is, which only means something from a producer in this process. One that keeps failing is left
    // alone: Direct3D can end the process over an invalid handle.
    for (size_t i = 0; i < count; ++i) {
        if (!failures.ShouldSkipFence(candidates[i]) &&
            SUCCEEDED(CallOpenSharedFence(failures, d3d11Device, candidates[i], &fence)))
            return fence;
    }
    for (size_t i = 0; i < count; ++i) {
        if (!failures.ShouldSkipTexture(candidates[i]) &&
            SUCCEEDED(CallOpenSharedResource(failures, d3d11Device, candidates[i], IID_PPV_ARGS(&fence))))
            return fence;
    }
    return nullptr;
}

bool VideoEncoder::AcquireFrameFence(HANDLE fenceHandle, uint64_t fenceValue, uint32_t sourcePid,
                                     ID3D11Fence** outFence) {
    *outFence = nullptr;
    if (fenceValue == 0 || !fenceHandle || fenceHandle == INVALID_HANDLE_VALUE)
        return true;
    if (sourcePid > 0 && sourcePid == cachedSourcePid && fenceHandle == cachedFenceHandle && cachedD3D11Fence) {
        cachedD3D11Fence->AddRef();
        *outFence = cachedD3D11Fence;
        return true;
    }
    HRESULT openResult = E_FAIL;
    ID3D11Fence* const fence = OpenFrameFence(fenceHandle, sourcePid, &openResult);
    if (!fence) {
        // Without it nobody can tell whether the picture is finished: a torn one is worse than a repeated one. The
        // frame is tried again, and the producer publishes a new fence when it recreates its transport.
        const auto log = diagnostics.fenceUnavailableLog.Observe(
            ce::log_meter::FieldKey(reinterpret_cast<uintptr_t>(fenceHandle), sourcePid, cachedTransportGeneration),
            GetTickCount64());
        if (log) {
            DLL_Log("[VideoEncoder] Frame %d: the frame's fence cannot be opened (handle=%p value=%llu pid=%u generation=%u "
                    "HR=%08lX); deferring it%s", encodeFrameCounter, fenceHandle,
                    static_cast<unsigned long long>(fenceValue), sourcePid, cachedTransportGeneration,
                    static_cast<unsigned long>(openResult), ce::log_meter::SuppressedNote(log.suppressed).c_str());
        }
        lastFrameDeferred.store(true, std::memory_order_relaxed);
        return false;
    }
    if (sourcePid > 0) {
        DLL_Log("[VideoEncoder] Opened the producer's fence (handle=%p pid=%u generation=%u)", fenceHandle, sourcePid,
                cachedTransportGeneration);
        if (cachedD3D11Fence)
            cachedD3D11Fence->Release();
        fence->AddRef();
        cachedD3D11Fence = fence;
        cachedFenceHandle = fenceHandle;
        cachedSourcePid = sourcePid;
    }
    *outFence = fence;
    return true;
}
