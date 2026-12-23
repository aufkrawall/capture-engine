#pragma once

// The encoder's hardware frames pool, and taking a frame from it.
//
// av_hwframe_get_buffer stores a new frames-context reference in frame->hw_frames_ctx and overwrites whatever is
// there without releasing it. A reference set before the call is therefore lost: the frames context never reaches a
// zero count, so its pool textures and the D3D11 device they belong to outlive the recording. A media process hid it
// by exiting; on a runtime thread every recording left its encoder device behind (about 22 driver threads and
// ~245 MiB VRAM each, SDK run 2026-10-21) and every encoded frame leaked one reference.

extern "C" {
#include <libavutil/buffer.h>
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
}

namespace ce::media {

// FFmpeg's hardware device around `device`, with a reference of its own. nullptr on failure.
inline AVBufferRef* WrapEncoderDevice(ID3D11Device* device) {
    AVBufferRef* wrapped = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
    if (!wrapped)
        return nullptr;
    auto* hw = reinterpret_cast<AVD3D11VADeviceContext*>(reinterpret_cast<AVHWDeviceContext*>(wrapped->data)->hwctx);
    device->AddRef();
    hw->device = device;
    if (av_hwdevice_ctx_init(wrapped) < 0)
        av_buffer_unref(&wrapped);
    return wrapped;
}

inline AVBufferRef* AllocateD3D11FramesContext(AVBufferRef* deviceCtx, AVPixelFormat swFormat, int width, int height,
                                        UINT miscFlags, UINT extraBindFlags = 0) {
    AVBufferRef* framesRef = av_hwframe_ctx_alloc(deviceCtx);
    if (!framesRef)
        return nullptr;
    auto* frames = reinterpret_cast<AVHWFramesContext*>(framesRef->data);
    auto* framesHw = reinterpret_cast<AVD3D11VAFramesContext*>(frames->hwctx);
    frames->format = AV_PIX_FMT_D3D11;
    // RGB->YUV output is written directly into AVHWFrame-owned textures. NVENC
    // retains the AVFrame until that input is no longer in flight, so
    // lookahead/B-frame depth cannot recycle a surface the encoder still reads.
    framesHw->BindFlags |= D3D11_BIND_RENDER_TARGET | extraBindFlags;
    framesHw->MiscFlags |= miscFlags;
    frames->sw_format = swFormat;
    frames->width = width;
    frames->height = height;
    // Dynamic pool: one texture per frame (array slice 0), allocated on demand.
    frames->initial_pool_size = 0;
    if (av_hwframe_ctx_init(framesRef) < 0)
        av_buffer_unref(&framesRef);
    return framesRef;
}

// Fills `frame` from `framesCtx`'s pool; the frame then holds exactly the one frames-context reference FFmpeg adds.
// Returns av_hwframe_get_buffer's result.
inline int GetEncoderPoolFrame(AVBufferRef* framesCtx, AVFrame* frame) {
    av_buffer_unref(&frame->hw_frames_ctx);
    return av_hwframe_get_buffer(framesCtx, frame, 0);
}

}  // namespace ce::media
