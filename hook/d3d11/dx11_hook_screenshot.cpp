#include "dx11_hook_internal.h"

#include "common/overlay/third_party_capture_policy.h"
#include "dx11_frame_phases.h"
#include "dx11_held_clean_capture.h"
#include "dx11_overlay_gpu_timer.h"
#include "hook/metrics/perf_logger.h"

namespace {
thread_local DX11FramePhases t_framePhases;
// A capture that ran before this present opened the frame's phases: the deep-body route takes
// the snapshot at the overlay's first submit, ahead of the site that resets t_framePhases.
thread_local int32_t t_preOverlayCaptureUs = 0;
}  // namespace

DX11FramePhases TakeDX11FramePhases() {
    DX11FramePhases phases = t_framePhases;
    const int64_t captureUs = static_cast<int64_t>(phases.captureUs) + t_preOverlayCaptureUs;
    phases.captureUs = static_cast<int32_t>(captureUs < INT32_MAX ? captureUs : INT32_MAX);
    t_framePhases = {};
    t_preOverlayCaptureUs = 0;
    return phases;
}

void DiscardStaleDX11FramePhases() {
    t_framePhases = {};
}

void DX11FramePhasesAddCaptureUs(int64_t elapsedUs) {
    if (elapsedUs <= 0) {
        return;
    }
    const int64_t totalUs = static_cast<int64_t>(t_preOverlayCaptureUs) + elapsedUs;
    t_preOverlayCaptureUs = static_cast<int32_t>(totalUs < INT32_MAX ? totalUs : INT32_MAX);
}


OverlayConfig GetActiveDX11OverlayConfig(SharedMemoryLayout* shm) {


    OverlayConfig cfg{};
    cfg.captureIncludeOverlay = true;
    cfg.screenshotIncludeOverlay = true;
    cfg.captureIncludeThirdPartyOverlays = true;
    cfg.screenshotIncludeThirdPartyOverlays = true;
    if (shm) {
        cfg = shm->ReadOverlayConfig();
    }
    return cfg;

}
// Every return path here either queues the pixels or completes the request as
// failed, so a true answer means the request is spent: a pre-overlay caller may
// skip its own fallback, and nothing completes the same request twice.
bool CaptureDX11Screenshot(IDXGISwapChain* pSwapChain,  SharedMemoryLayout* shm,  uint64_t requestId) {


    bool queued = false;
    ID3D11Texture2D* backbuffer = nullptr;
    pSwapChain->GetBuffer(kDX11ApplicationBackBuffer, IID_PPV_ARGS(&backbuffer));
    if (backbuffer) {
        ID3D11Device* device = nullptr;
        backbuffer->GetDevice(&device);
        if (device) {
            ID3D11DeviceContext* context = nullptr;
            device->GetImmediateContext(&context);
            if (context) {
                D3D11_TEXTURE2D_DESC textureDesc{};
                backbuffer->GetDesc(&textureDesc);
                const auto presentation =
                    DXGIShared::ResolveSwapChainPresentationContract(pSwapChain, textureDesc.Format);
                queued = SaveD3D11TextureAsScreenshotRaw(device, context, backbuffer, shm, requestId, presentation);
                context->Release();
            }
            device->Release();
        }
        backbuffer->Release();
    }
    if (!queued)
        CompleteScreenshotRequest(shm, requestId, ScreenshotRequestStatus::Failed, ERROR_READ_FAULT);
    return true;

}
bool SaveD3D10TextureAsScreenshot(ID3D10Device* device, ID3D10Texture2D* texture, SharedMemoryLayout* shm,
                                  uint64_t requestId, ce::presentation_color::PresentationContract presentation) {
    const ce::presentation_color::Encoding presentationEncoding = presentation.encoding;
    if (!device || !texture || presentationEncoding == ce::presentation_color::Encoding::Unsupported)
        return false;
    D3D10_TEXTURE2D_DESC desc;
    texture->GetDesc(&desc);

    D3D10_TEXTURE2D_DESC stagingDesc = desc;
    stagingDesc.Usage = D3D10_USAGE_STAGING;
    stagingDesc.BindFlags = 0;
    stagingDesc.CPUAccessFlags = D3D10_CPU_ACCESS_READ;
    stagingDesc.MiscFlags = 0;

    bool queued = false;
    ID3D10Texture2D* staging = nullptr;
    if (SUCCEEDED(device->CreateTexture2D(&stagingDesc, nullptr, &staging))) {
        device->CopyResource(staging, texture);
        D3D10_MAPPED_TEXTURE2D mapped;
        if (SUCCEEDED(staging->Map(0, D3D10_MAP_READ, 0, &mapped))) {
            ScreenshotPixelFormat pixelFormat = ScreenshotPixelFormat::BGRA8;
            ScreenshotColorEncoding colorEncoding = ScreenshotColorEncoding::SRGB;
            if (desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM || desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) {
                pixelFormat = ScreenshotPixelFormat::RGBA8;
            } else if (desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM) {
                pixelFormat = ScreenshotPixelFormat::R10G10B10A2;
                colorEncoding = presentationEncoding == ce::presentation_color::Encoding::Hdr10Pq
                                    ? ScreenshotColorEncoding::BT2020_PQ
                                    : ScreenshotColorEncoding::BT709_G22;
            } else if (desc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
                pixelFormat = ScreenshotPixelFormat::RGBA16F;
                colorEncoding = ScreenshotColorEncoding::LinearScRGB;
            }
            queued = QueueScreenshotPixels(shm, requestId, static_cast<const uint8_t*>(mapped.pData), desc.Width,
                                           desc.Height, mapped.RowPitch, pixelFormat, colorEncoding,
                                           ScreenshotHeaderFlagsFor(presentation));
            staging->Unmap(0);
        }
        staging->Release();
    }
    return queued;
}

bool CaptureDX10Screenshot(IDXGISwapChain* pSwapChain,  SharedMemoryLayout* shm,  uint64_t requestId) {


    ID3D10Device* device = nullptr;
    if (FAILED(pSwapChain->GetDevice(__uuidof(ID3D10Device), (void**)&device))) {
        ID3D10Device1* device10_1 = nullptr;
        if (FAILED(pSwapChain->GetDevice(__uuidof(ID3D10Device1), (void**)&device10_1))) {
            CompleteScreenshotRequest(shm, requestId, ScreenshotRequestStatus::Failed, ERROR_NOT_SUPPORTED);
            return true;
        }
        device = device10_1;
    }

    bool queued = false;
    ID3D10Texture2D* backbuffer = nullptr;
    if (SUCCEEDED(pSwapChain->GetBuffer(kDX11ApplicationBackBuffer, __uuidof(ID3D10Texture2D), (void**)&backbuffer))) {
        D3D10_TEXTURE2D_DESC bbDesc;
        backbuffer->GetDesc(&bbDesc);
        queued = SaveD3D10TextureAsScreenshot(device, backbuffer, shm, requestId,
                                              DXGIShared::ResolveSwapChainPresentationContract(pSwapChain, bbDesc.Format));
        backbuffer->Release();
    }

    device->Release();
    if (!queued)
        CompleteScreenshotRequest(shm, requestId, ScreenshotRequestStatus::Failed, ERROR_READ_FAULT);
    return true;

}
bool CaptureRequestedDX11Screenshot(IDXGISwapChain* pSwapChain,  SharedMemoryLayout* shm,  uint64_t requestId) {


    if (!shm || requestId == 0)
        return false;  // nothing was attempted: the caller's own fallback still owns the request

    const DXGIShared::APIType swapChainApi = DetectSwapChainAPITypeForDX11Hook(pSwapChain);
    if (swapChainApi == DXGIShared::APIType::D3D10) {
        return CaptureDX10Screenshot(pSwapChain, shm, requestId);
    }

    if (swapChainApi != DXGIShared::APIType::D3D11) {
        HookLog("DX11 Screenshot: Unsupported swapchain API %s", GetDX11HookBaseAPIName(swapChainApi));
        CompleteScreenshotRequest(shm, requestId, ScreenshotRequestStatus::Failed, ERROR_NOT_SUPPORTED);
        return true;
    }

    return CaptureDX11Screenshot(pSwapChain, shm, requestId);
}
void ProcessDX11FrameWithOverlayOrdering(IDXGISwapChain* pSwapChain) {


    // What a third-party overlay submitted this frame must not outlive the Present
    // that consumes it, whichever way this function returns
    // (dx11_pre_third_party_capture.h).
    ce::dx11_pre_third_party::FrameResetScope thirdPartyFrameReset;
    // A clean copy an overlay's first submit held for CE's own overlay is handed over before this Present returns,
    // drawn onto by the overlay pass below or as it is (dx11_held_clean_capture.h).
    const auto releaseHeldCopies =
        ce::make_scope_guard([pSwapChain]() { ce::dx11_held_clean_capture::Release(pSwapChain); });

    dx11_hook_g_UnsafeSwapChainObserved = false;
    if (!pSwapChain)
        return;

    SharedMemoryLayout* shm = g_IPC ? g_IPC->GetSharedMem() : nullptr;
    DXGI_SWAP_CHAIN_DESC swapChainDesc{};
    if (shm) {
        auto presentationEncoding = ce::presentation_color::Encoding::Unsupported;
        if (SUCCEEDED(pSwapChain->GetDesc(&swapChainDesc))) {
            presentationEncoding =
                DXGIShared::ResolveSwapChainPresentationEncoding(pSwapChain, swapChainDesc.BufferDesc.Format);
        }
        shm->SetPresentsHDR(GetCurrentProcessId(), ce::presentation_color::IsHDR(presentationEncoding));
    }
    OverlayConfig overlayCfg = GetActiveDX11OverlayConfig(shm);
    const bool shouldDrawOverlay = shm && overlayCfg.showOverlay;
    const bool captureAfterOverlay = shouldDrawOverlay && overlayCfg.captureIncludeOverlay;
    const uint64_t screenshotRequestId = GetPendingScreenshotRequestId(shm);
    const bool screenshotRequested = screenshotRequestId != 0;
    const bool screenshotAfterOverlay = shouldDrawOverlay && overlayCfg.screenshotIncludeOverlay;

    // Third-party injected overlays (RTSS, Steam, Discord, ...) draw into the same back
    // buffer CE captures, so while either setting asks for exclusion the context hooks
    // snapshot the frame at their first submit and this site skips what they took
    // (dx11_pre_third_party_capture.h). Both settings default to on, which leaves the
    // hot-path detours a single relaxed atomic load.
    const bool recording = g_IPC && g_IPC->IsRecording();
    // Recording through this path always means the injected video capture feeds the
    // encoder (WGC/DXGI sessions never request hook copies), so both video inputs of the
    // demand carry the same bit.
    const ce::third_party_capture::CaptureExclusionDemand thirdPartyDemand = ce::third_party_capture::EvaluateDemand(
        recording, recording, overlayCfg.captureIncludeThirdPartyOverlays, screenshotRequested,
        overlayCfg.screenshotIncludeThirdPartyOverlays);
    const bool thirdPartyExclusionConfigured = thirdPartyDemand.AnyNeeded();
    ce::dx11_pre_third_party::NoteActiveSwapChain11(pSwapChain, dx11_hook_g_pd3dDeviceContext);
    if (thirdPartyExclusionConfigured) {
        // Forced AF installs the same context hooks, but only while it is on and only on
        // the context it reached; exclusion must not depend on it.
        ce::dx11_pre_third_party::EnsureCaptureOrderingHooks(pSwapChain);
    }
    // Only the gate: the hot path reads the demand itself, so a request that arrives
    // after this Present is still taken before an overlay draws over its frame.
    ce::dx11_pre_third_party::PublishExclusionGate(thirdPartyExclusionConfigured);
    // Whatever an overlay already snapshotted ahead of this Present replaces the capture,
    // screenshot and sharpen this site would otherwise run on a frame that contains it.
    const ce::third_party_capture::PresentSitePlan presentPlan = ce::third_party_capture::PlanPresentSite(
        recording, screenshotRequested, screenshotRequestId, ce::dx11_pre_third_party::FrameCaptureSnapshot());

    // The perf CSV's breakdown: CE's own phases, timed only while it is written.
    const bool timePhases = PerfLogger::Get().IsEnabled();
    t_framePhases = {};
    const auto elapsedUs = [](int64_t startUs) { return static_cast<int32_t>(PerfLogger::GetQpcUs() - startUs); };

    auto doCapture = [&](bool afterOverlay) {
        if (g_IPC && g_IPC->IsRecording() && !ShouldSkipCaptureForTargetCadence(shm, "DX11")) {
            const int64_t startUs = timePhases ? PerfLogger::GetQpcUs() : 0;
            dx11_hook_g_CaptureUsesOverlayRTV = afterOverlay;
            auto captureGuard = ce::make_scope_guard([]() { dx11_hook_g_CaptureUsesOverlayRTV = false; });
            dx11_hook_g_DX11Capture.CaptureFrame(pSwapChain);
            if (timePhases) {
                t_framePhases.captureUs += elapsedUs(startUs);
            }
        }
    };

    auto doScreenshot = [&]() {
        if (screenshotRequested) {
            const int64_t startUs = timePhases ? PerfLogger::GetQpcUs() : 0;
            CaptureRequestedDX11Screenshot(pSwapChain, shm, screenshotRequestId);
            if (timePhases) {
                t_framePhases.captureUs += elapsedUs(startUs);
            }
        }
    };

    // Before capture and before the overlay: the recording and the screen both
    // show the filtered frame, and CE's own overlay pixels are written after the
    // filter has already run so they are never sharpened.
    if (presentPlan.runNormalPostProcess) {
        SharpenDX11PresentedFrame(pSwapChain);
    }

    if (presentPlan.runNormalVideoCapture && !captureAfterOverlay) {
        doCapture(false);
    }
    if (presentPlan.runNormalScreenshot && !screenshotAfterOverlay) {
        doScreenshot();
    }
    if (shouldDrawOverlay) {
        const int64_t startUs = timePhases ? PerfLogger::GetQpcUs() : 0;
        DrawDX11Overlay(pSwapChain);
        if (timePhases) {
            t_framePhases.overlayUs = elapsedUs(startUs);
            t_framePhases.overlayGpuUs = ce::dx11_overlay_gpu::PollLatestUs(dx11_hook_g_pd3dDeviceContext);
        }
    }
    if (dx11_hook_g_UnsafeSwapChainObserved)
        return;
    if (presentPlan.runNormalVideoCapture && captureAfterOverlay) {
        doCapture(true);
    }
    if (presentPlan.runNormalScreenshot && screenshotAfterOverlay) {
        doScreenshot();
    }

}
