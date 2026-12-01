#include "dx12_hook_internal.h"
#include "hook/present/present_stage_cost.h"
#include "hook/runtime/hook_clock.h"
#include "dx12_hook_process_session.h"

ProcessFrameFlow FrameProcessSession::PublishPostOverlayCapture() {
    // The overlay-free capture sits inside the overlay draw chain. When that chain
    // did not run (overlay backend not initialized, e.g. on a runtime-owned FSR FG
    // chain, or its draw was skipped) the frame is still recorded here.
    // Third-party injected overlay exclusion: a pre-overlay capture in the overlay's own
    // ExecuteCommandLists submission already took this frame, and that copy is the one without its
    // pixels. Neither the overlay-included capture nor this fallback may copy the frame again.
    const bool thirdPartyCapturedThisFrame = thirdPartyFrameState.preThirdPartyVideoCaptured;
    const bool overlayFreeCaptureMissedByDraw = captureBeforeOverlay && !captureBeforeOverlayPublished;
    if (overlayFreeCaptureMissedByDraw && !thirdPartyCapturedThisFrame) {
        static std::atomic<uint64_t> s_overlayFreeFallbackCount{0};
        const uint64_t fallbackCount = s_overlayFreeFallbackCount.fetch_add(1, std::memory_order_relaxed) + 1;
        if (fallbackCount <= 5 || (fallbackCount % 3000) == 0) {
            HookLogImportant(
                "DX12: Overlay-free capture published after the overlay draw chain did not reach it "
                "(overlayInit=%d syncInit=%d independentFSRTopmost=%d runtimeOwns=%d count=%llu)",
                dx12_hook_g_State.overlayInit ? 1 : 0, dx12_hook_g_State.syncInit ? 1 : 0,
                independentFSRTopmostCompositedThisPresent ? 1 : 0, dx12_hook_g_FGRuntimeOwnsSwapchain ? 1 : 0,
                static_cast<unsigned long long>(fallbackCount));
        }
    }
    // A pre-overlay capture already took this frame, and that copy is the one without the overlay's
    // pixels: nothing may copy over it here.
    //
    // `capture_include_overlay` against the exclusion: this copy is the only one that carries CE's own
    // overlay (drawn onto the back buffer above, after the clean copy), and it is exactly the one that
    // must not run once a third-party overlay submitted before this Present - the back buffer already
    // holds its pixels, so copying here would record them and undo the exclusion. The clean copy wins
    // and the frame is recorded without CE's overlay; dx12_pre_third_party_capture.cpp logs that
    // once per chain at the point it claims the frame. A frame no third-party overlay touched still
    // reaches this copy, so CE's overlay is in the recording whenever nothing else polluted it.
    if (captureAfterOverlay || overlayFreeCaptureMissedByDraw) {
        if (!thirdPartyCapturedThisFrame) {
            ce::present_stage_cost::StageScope captureStage(ce::present_stage_cost::Stage::kCapture);
            int64_t captureStartUs = PerfLogger::GetQpcUs();
            if (PublishDX12CapturedFrame(pSwapChain, captureShm, gameQueue, hasCurrentBackBufferIdx,
                                         currentBackBufferIdx)) {
                // The frame is taken for this Present; an overlay submission forwarded later must
                // not copy it a second time.
                ce::dx12_pre_third_party_capture::NotePresentFrameVideoCaptured();
            }
            const int64_t captureUs = PerfLogger::GetQpcUs() - captureStartUs;
            perfMetrics.captureUs = static_cast<int32_t>(captureUs);
            if (diagnostics) {
                diagnostics->captureUs += captureUs;
            }
        }
    }
    return ProcessFrameFlow::kContinue;
}
