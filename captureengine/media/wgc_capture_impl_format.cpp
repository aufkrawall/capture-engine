#include "wgc_capture_internal.h"

#include "screen_grab_format.h"


#if HAS_WGC

int64_t WGCCapture::Impl::NormalizeSourceFrameQpc(int64_t sourceFrameQpc,  bool* duplicateSourceTimestamp) {


        if (duplicateSourceTimestamp) {
            *duplicateSourceTimestamp = false;
        }
        if (sourceFrameQpc <= 0) {
            return 0;
        }

        const int64_t rawSourceFrameQpc = sourceFrameQpc;
        const int64_t lastObservedRawSourceQpc = lastObservedRawSourceQpc_.load(std::memory_order_relaxed);
        const int64_t lastAssignedSourceQpc = lastAssignedSourceQpc_.load(std::memory_order_relaxed);
        if (lastAssignedSourceQpc > 0 && rawSourceFrameQpc < lastAssignedSourceQpc) {
            if (duplicateSourceTimestamp) {
                *duplicateSourceTimestamp = true;
            }
            normalizedDuplicateTimestampCount_.fetch_add(1, std::memory_order_relaxed);
            sourceFrameQpc = lastAssignedSourceQpc;
        } else if (lastObservedRawSourceQpc > 0 && rawSourceFrameQpc == lastObservedRawSourceQpc) {
            if (duplicateSourceTimestamp) {
                *duplicateSourceTimestamp = true;
            }
            normalizedDuplicateTimestampCount_.fetch_add(1, std::memory_order_relaxed);
            sourceFrameQpc = lastObservedRawSourceQpc;
        }

        if (rawSourceFrameQpc > lastObservedRawSourceQpc) {
            lastObservedRawSourceQpc_.store(rawSourceFrameQpc, std::memory_order_relaxed);
        }
        if (sourceFrameQpc > lastAssignedSourceQpc) {
            lastAssignedSourceQpc_.store(sourceFrameQpc, std::memory_order_relaxed);
        }
        return sourceFrameQpc;

}

void WGCCapture::Impl::UpdateCaptureFormatSelection() {


        hdrSwitch_.Reset();
        hdrRecheckUrgent_.store(false, std::memory_order_release);
        outputBitsPerColor_ = 8;
        outputColorSpace_ = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;

        DXGI_OUTPUT_DESC1 desc1 = {};
        auto display = ce::display_color::Mode::kUnknown;
        const HMONITOR monitor = ResolveTargetMonitor();
        if (displays_.Describe(monitor, desc1)) {
            outputBitsPerColor_ = desc1.BitsPerColor;
            outputColorSpace_ = desc1.ColorSpace;
            display = ce::display_color::IsHdr(desc1.ColorSpace) ? ce::display_color::Mode::kHdr
                                                                 : ce::display_color::Mode::kSdr;
        }
        confirmedMonitor_.store(display != ce::display_color::Mode::kUnknown ? monitor : nullptr,
                                std::memory_order_release);
        const ScreenGrabFormat selected =
            SelectScreenGrabFormat(display, outputBitsPerColor_, requireHighPrecisionCapture_);
        useHighPrecisionCapture_ = selected.highPrecision;
        captureIsHDR_ = selected.hdr;
        captureDxgiFormat_ = selected.format;
        capturePixelFormat_ = selected.hdr ? winrt::DirectXPixelFormat::R16G16B16A16Float
                              : selected.highPrecision ? winrt::DirectXPixelFormat::R10G10B10A2UIntNormalized
                                                       : winrt::DirectXPixelFormat::B8G8R8A8UIntNormalized;
        if (display == ce::display_color::Mode::kUnknown) {
            LogWarn("[WGC] Windows does not say what the display shows; capturing it as HDR (%s) until it does",
                    DescribeCaptureFormat());
            return;
        }

        LogInfo(
            "[WGC] Output probe: bpc=%u colorSpace=%d hdr=%s highPrecision=%s requireHighPrecision=%s "
            "captureFormat=%s",
            outputBitsPerColor_, (int)outputColorSpace_, captureIsHDR_ ? "YES" : "NO",
            useHighPrecisionCapture_ ? "YES" : "NO", requireHighPrecisionCapture_ ? "YES" : "NO",
            DescribeCaptureFormat());

}

#endif
