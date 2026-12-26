#pragma once

#include <dxgiformat.h>
#include <cstdint>

#include "video_format_policy.h"

// Retained WGC/DXGI smoothness reservoir route (llm-wiki/wgc-reservoir-vram-design.md).
//
// The reservoir holds the fixed smoothness delay as raw frames. Storing them
// already converted to the encoder's NV12/P010 input costs 1.5/3 bytes per
// pixel instead of 4 (R10/BGRA8) or 8 (HDR FP16), with the same frame count.
// The ingress conversion runs the encoder's own shaders and parameters, so a
// frame without overlays reaches the encoder with the codes today's
// encode-time conversion would produce. Cursor and face camera are then
// composited per output slot in YUV (YuvOverlayPatcher).
//
// Every case whose encode-time conversion depends on live state or a
// different pipeline keeps the RGB reservoir: output scaling (VideoProcessor
// scaler), HDR-to-SDR tone mapping and SDR in an HDR recording (live SDR
// white), odd sizes (4:2:0) and HDR sources that are not FP16 scRGB (cursor
// blending domain). A split capture
// device (always for DXGI duplication) converts on its own device into a
// keyed-mutex slot shared with the encoder's device; that needs both devices
// to share the slot format, otherwise the reservoir stays RGB.
//
// 10-bit frames are retained as packed P010 (common/capture/packed_p010_layout.h,
// 16 instead of 24 bits per pixel, the same codes) whenever the capture side
// allows it, the encoder's unpack shaders are prepared and a split device can
// share R16_UINT; otherwise as P010.

namespace ce::video_format {

struct RetainedFrameRouteInputs {
    DXGI_FORMAT sourceFormat = DXGI_FORMAT_UNKNOWN;
    uint32_t width = 0;
    uint32_t height = 0;
    bool sourceIsHdr = false;
    bool hdrOutput = false;
    bool use10BitOutput = false;
    bool formatResolved = false;     // the encoder could resolve a 4:2:0 D3D11 input format
    bool encoderUsesYuvInput = false;  // NV12/P010 frames (not the direct RGB path)
    bool scaling = false;
    bool sameDevice = false;
    // Split capture device: it can open an NV12 / P010 slot the encoder's device created.
    bool splitShareNv12 = false;
    bool splitShareP010 = false;
    bool splitSharePackedP010 = false;
    bool allowPackedP010 = false;   // wgc_retained_packed_p010
    bool packedP010Ready = false;   // the encoder can unpack (PackedP010Unpacker::PrepareShaders)
    bool enabled = false;
    bool geometryMismatch = false;   // the encoder already locked a different frame size
};

struct RetainedFrameRouteDecision {
    bool yuv = false;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    RgbColorTransform normalizeTransform = RgbColorTransform::kNone;
    // Precision of the RGB image the encode-time conversion used to read:
    // overlays blend at this precision before the YUV conversion.
    uint32_t rgbLevels = 0;
    const char* reason = "";
    const char* packing = "";  // why a 10-bit route is or is not packed P010 (log only)
};

inline uint32_t RetainedSourceRgbLevels(DXGI_FORMAT format) {
    switch (format) {
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
            return 255u;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
            // FP16 is normalized to an RGB10 intermediate before conversion.
            return 1023u;
        default:
            return 0u;
    }
}

inline RetainedFrameRouteDecision DecideRetainedFrameRoute(const RetainedFrameRouteInputs& in) {
    RetainedFrameRouteDecision out;
    if (!in.enabled) {
        out.reason = "disabled";
    } else if (in.scaling) {
        out.reason = "output scaling";
    } else if (in.width == 0 || in.height == 0 || (in.width & 1u) != 0 || (in.height & 1u) != 0) {
        out.reason = "odd frame size";
    } else if (in.geometryMismatch) {
        out.reason = "encoder geometry locked to another size";
    } else if (!in.formatResolved) {
        out.reason = "encoder format unresolved";
    } else if (!in.encoderUsesYuvInput) {
        out.reason = "direct RGB encoder input";
    } else if (RetainedSourceRgbLevels(in.sourceFormat) == 0u) {
        out.reason = "source format";
    } else if (in.sourceIsHdr && !in.hdrOutput) {
        out.reason = "HDR-to-SDR tone map";
    } else if (in.hdrOutput && !in.sourceIsHdr) {
        out.reason = "SDR source in an HDR recording";
    } else if (in.hdrOutput && (!IsFp16RgbInputFormat(in.sourceFormat) || !in.use10BitOutput)) {
        out.reason = "HDR source is not FP16 scRGB";
    } else {
        const bool packedShareable = in.sameDevice || in.splitSharePackedP010;
        const bool packed = in.use10BitOutput && in.allowPackedP010 && in.packedP010Ready && packedShareable;
        if (!in.use10BitOutput) {
            out.packing = "8-bit";
        } else if (!in.allowPackedP010) {
            out.packing = "disabled by wgc_retained_packed_p010=false";
        } else if (!in.packedP010Ready) {
            out.packing = "unpack shaders unavailable";
        } else if (!packedShareable) {
            out.packing = "split capture device cannot share R16_UINT";
        } else {
            out.packing = "packed";
        }
        if (!packed && !in.sameDevice && !(in.use10BitOutput ? in.splitShareP010 : in.splitShareNv12)) {
            out.reason = in.use10BitOutput ? "split capture device cannot share P010"
                                           : "split capture device cannot share NV12";
            return out;
        }
        out.yuv = true;
        out.format = packed ? ce::packed_p010::kSlotFormat
                            : (in.use10BitOutput ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12);
        out.normalizeTransform = GetRgbColorTransform(in.sourceFormat, in.sourceIsHdr, in.hdrOutput);
        out.rgbLevels = RetainedSourceRgbLevels(in.sourceFormat);
        if (in.hdrOutput)
            out.reason = packed ? "yuv (scRGB to PQ, packed P010)" : "yuv (scRGB to PQ P010)";
        else
            out.reason = packed ? "yuv (packed P010)" : "yuv";
    }
    return out;
}

}  // namespace ce::video_format
