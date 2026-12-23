// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/agent/agent_thumbnail_image.h"

#include <windows.h>

// WIC: the only PNG and JPEG encoder this build has. FFmpeg is configured with `--disable-encoders` and then only the
// audio and video encoders the recorder needs (tools/build/build_ffmpeg.py), so no PNG or MJPEG encoder is linked -
// and WIC is part of Windows, which is why the app and the test image already import windowscodecs.
#include <objbase.h>
#include <shobjidl.h>
#include <wincodec.h>

// The FFmpeg headers this build ships carry no `extern "C"` guard of their own, so they are wrapped the way the
// mediaengine units and agent_probe_media.cpp wrap them.
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/frame.h>
#include <libavutil/log.h>
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "frontend/agent/agent_paths.h"

namespace ce::frontend::agent {
namespace {

// One COM interface pointer for the duration of a call, released on every path out.
template <typename T>
class ComRef {
public:
    ComRef() = default;
    ~ComRef() {
        if (pointer_ != nullptr)
            pointer_->Release();
    }
    ComRef(const ComRef&) = delete;
    ComRef& operator=(const ComRef&) = delete;
    T* operator->() const {
        return pointer_;
    }
    T* get() const {
        return pointer_;
    }
    T** PutTyped() {
        return &pointer_;
    }

private:
    T* pointer_ = nullptr;
};

std::string HexResult(HRESULT result) {
    char text[16] = {};
    std::snprintf(text, sizeof(text), "0x%08lx", static_cast<unsigned long>(result));
    return text;
}

// FFmpeg closes its context through a pointer it also clears, so the deleter hands it a copy of its own.
struct DemuxerCloser {
    void operator()(AVFormatContext* context) const {
        if (context != nullptr)
            avformat_close_input(&context);
    }
};
using Demuxer = std::unique_ptr<AVFormatContext, DemuxerCloser>;

struct CodecCloser {
    void operator()(AVCodecContext* context) const {
        if (context != nullptr)
            avcodec_free_context(&context);
    }
};
using Codec = std::unique_ptr<AVCodecContext, CodecCloser>;

struct FrameCloser {
    void operator()(AVFrame* frame) const {
        if (frame != nullptr)
            av_frame_free(&frame);
    }
};
using Frame = std::unique_ptr<AVFrame, FrameCloser>;

struct PacketCloser {
    void operator()(AVPacket* packet) const {
        if (packet != nullptr)
            av_packet_free(&packet);
    }
};
using Packet = std::unique_ptr<AVPacket, PacketCloser>;

struct ScalerCloser {
    void operator()(SwsContext* context) const {
        if (context != nullptr)
            sws_freeContext(context);
    }
};
using Scaler = std::unique_ptr<SwsContext, ScalerCloser>;

// FFmpeg writes its diagnostics to stderr and several demuxers and decoders name the file they could not read. This
// process logs through the tray's [WebUI.Agent] lines and none of them may carry a path, so the level is quieted for
// the duration of one decode and put back afterwards - the same borrow agent_probe_media.cpp takes, and safe for the
// same reason: the agent's session runs on one thread and has no other libavcodec user.
class QuietCodecLog {
public:
    QuietCodecLog() : previous_(av_log_get_level()) {
        av_log_set_level(AV_LOG_QUIET);
    }
    ~QuietCodecLog() {
        av_log_set_level(previous_);
    }
    QuietCodecLog(const QuietCodecLog&) = delete;
    QuietCodecLog& operator=(const QuietCodecLog&) = delete;

private:
    int previous_ = 0;
};

// The largest scaling of a source that fits the box, never enlarged: a 640-pixel-wide recording asked for a 320 tile is
// halved, and a 200-pixel-wide clip asked for the same tile keeps its own 200 pixels instead of being blown up into a
// blur. Both answers are at least one pixel in each direction.
void FitIntoBox(uint32_t box_width, uint32_t box_height, uint32_t source_width, uint32_t source_height, uint32_t& width,
                uint32_t& height) {
    width = source_width;
    height = source_height;
    if (source_width <= box_width && source_height <= box_height)
        return;
    // The comparison is cross-multiplied rather than divided, so no rounding decides which edge runs out first.
    const uint64_t by_width = static_cast<uint64_t>(source_height) * box_width;
    const uint64_t by_height = static_cast<uint64_t>(source_width) * box_height;
    if (by_width <= by_height) {
        width = box_width;
        height = static_cast<uint32_t>((std::max)(1ull, by_width / source_width));
    } else {
        height = box_height;
        width =
            static_cast<uint32_t>((std::max)(1ull, static_cast<uint64_t>(source_width) * box_height / source_height));
    }
}

// A big-endian 16- or 32-bit word at `offset`, or false when `head` does not carry it.
bool ReadBigEndian(std::string_view head, size_t offset, size_t bytes, uint32_t& out) {
    if (offset + bytes > head.size())
        return false;
    uint32_t value = 0;
    for (size_t index = 0; index < bytes; ++index)
        value = (value << 8) | static_cast<unsigned char>(head[offset + index]);
    out = value;
    return true;
}

}  // namespace

bool ReadImageSize(std::string_view head, uint32_t& width, uint32_t& height) {
    width = 0;
    height = 0;
    // PNG: the eight-byte signature, then the IHDR chunk whose type sits at 12 and whose two dimensions follow it.
    static constexpr uint8_t kPngMagic[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    if (head.size() >= 24 && std::memcmp(head.data(), kPngMagic, sizeof(kPngMagic)) == 0 &&
        head.substr(12, 4) == "IHDR") {
        if (!ReadBigEndian(head, 16, 4, width) || !ReadBigEndian(head, 20, 4, height))
            return false;
        return width > 0 && height > 0 && width <= kMaxSourceEdge && height <= kMaxSourceEdge;
    }
    // JPEG: SOI, then the segment walk. Every segment is a two-byte marker and a two-byte length that counts itself, so
    // the walk is bounded by the head it is given rather than by a length the file claims.
    if (head.size() < 4 || static_cast<unsigned char>(head[0]) != 0xFF || static_cast<unsigned char>(head[1]) != 0xD8)
        return false;
    size_t offset = 2;
    while (offset + 4 <= head.size()) {
        if (static_cast<unsigned char>(head[offset]) != 0xFF)
            return false;
        const unsigned char marker = static_cast<unsigned char>(head[offset + 1]);
        // The start, the end, a restart marker and TEM carry no length field.
        if (marker == 0x01 || marker == 0xD8 || marker == 0xD9 || (marker >= 0xD0 && marker <= 0xD7)) {
            offset += 2;
            continue;
        }
        uint32_t length = 0;
        if (!ReadBigEndian(head, offset + 2, 2, length) || length < 2)
            return false;
        // SOF0..SOF15 except the three that share the range: DHT (C4), JPG (C8) and DAC (CC).
        const bool is_frame_header =
            marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC;
        if (is_frame_header) {
            // Height precedes width in a frame header, and the samples-per-line and component words sit in front of
            // them: SOF, length, precision, height, width.
            if (!ReadBigEndian(head, offset + 5, 2, height) || !ReadBigEndian(head, offset + 7, 2, width))
                return false;
            return width > 0 && height > 0;
        }
        offset += 2 + length;
    }
    return false;
}

bool ShellThumbnail(const std::wstring& path, uint32_t box_width, uint32_t box_height, ThumbnailImage& out,
                    std::string& why) {
    ComRef<IShellItem> item;
    HRESULT result = SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(item.PutTyped()));
    if (FAILED(result)) {
        why = "the shell could not name the item (" + HexResult(result) + ")";
        return false;
    }
    ComRef<IShellItemImageFactory> factory;
    result = item->QueryInterface(IID_PPV_ARGS(factory.PutTyped()));
    if (FAILED(result)) {
        why = "the shell has no thumbnail source for this type (" + HexResult(result) + ")";
        return false;
    }
    const SIZE size = {static_cast<LONG>((std::min)(box_width, kMaxThumbnailEdge)),
                       static_cast<LONG>((std::min)(box_height, kMaxThumbnailEdge))};
    HBITMAP bitmap = nullptr;
    result = factory->GetImage(size, SIIGBF_THUMBNAILONLY | SIIGBF_BIGGERSIZEOK | SIIGBF_RESIZETOFIT, &bitmap);
    if (FAILED(result) || bitmap == nullptr) {
        // E_FAIL or S_FALSE here is the ordinary answer for a type with no thumbnail handler, which is why the body
        // treats it as "decode it instead" rather than as an error.
        why = "the shell has no thumbnail (" + HexResult(result) + ")";
        return false;
    }
    BITMAP measured = {};
    if (GetObjectW(bitmap, sizeof(measured), &measured) == 0 || measured.bmWidth <= 0 || measured.bmHeight <= 0 ||
        measured.bmWidth > static_cast<LONG>(kMaxThumbnailEdge) ||
        measured.bmHeight > static_cast<LONG>(kMaxThumbnailEdge)) {
        // A provider is free to answer bigger than the box it was given; the bound above is what keeps a broken or
        // hostile provider from sizing this process's buffer.
        DeleteObject(bitmap);
        why = "the shell answered a picture this build does not scale";
        return false;
    }
    const uint32_t width = static_cast<uint32_t>(measured.bmWidth);
    const uint32_t height = static_cast<uint32_t>(measured.bmHeight);
    BITMAPINFO info = {};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = static_cast<LONG>(width);
    // Negative height asks for the rows top down, which is the layout ThumbnailImage promises.
    info.bmiHeader.biHeight = -static_cast<LONG>(height);
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    ThumbnailImage result_image;
    result_image.width = width;
    result_image.height = height;
    result_image.pixels.resize(static_cast<size_t>(width) * height * 4);
    const HDC device = GetDC(nullptr);
    const int copied =
        device == nullptr ? 0 : GetDIBits(device, bitmap, 0, height, result_image.pixels.data(), &info, DIB_RGB_COLORS);
    if (device != nullptr)
        ReleaseDC(nullptr, device);
    DeleteObject(bitmap);
    if (copied != static_cast<int>(height)) {
        why = "the shell's picture could not be read (Win32 " + std::to_string(GetLastError()) + ")";
        return false;
    }
    // The shell's DIB is premultiplied where it is translucent; the encoder is handed the PBGRA format for it and
    // unpremultiplies on the way into the PNG, so nothing is converted here.
    out = std::move(result_image);
    return true;
}

bool DecodeKeyframe(const std::wstring& path, uint32_t box_width, uint32_t box_height, ThumbnailImage& out,
                    std::string& why) {
    if (box_width == 0 || box_height == 0) {
        why = "the box has no size";
        return false;
    }
    std::string utf8;
    if (!WideToUtf8(path, utf8)) {
        why = "the path is not UTF-8";
        return false;
    }
    QuietCodecLog quiet;
    AVFormatContext* raw = nullptr;
    const int opened = avformat_open_input(&raw, utf8.c_str(), nullptr, nullptr);
    Demuxer demuxer(raw);
    if (opened < 0) {
        why = "the container could not be opened (av " + std::to_string(opened) + ")";
        return false;
    }
    // A file written without a trailer has no index; reading its stream parameters is what finds the first keyframe
    // such a file still carries.
    (void)avformat_find_stream_info(demuxer.get(), nullptr);
    const int stream_index = av_find_best_stream(demuxer.get(), AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (stream_index < 0) {
        why = "the file has no video stream this build reads";
        return false;
    }
    AVStream* stream = demuxer->streams[stream_index];
    const AVCodec* codec = avcodec_find_decoder(stream->codecpar->codec_id);
    if (codec == nullptr) {
        why = "no decoder for codec id " + std::to_string(static_cast<int>(stream->codecpar->codec_id));
        return false;
    }
    Codec context(avcodec_alloc_context3(codec));
    if (!context || avcodec_parameters_to_context(context.get(), stream->codecpar) < 0 ||
        avcodec_open2(context.get(), codec, nullptr) < 0) {
        why = "the decoder could not be opened";
        return false;
    }
    Frame frame(av_frame_alloc());
    Packet packet(av_packet_alloc());
    if (!frame || !packet) {
        why = "the decoder had no memory for a frame";
        return false;
    }
    // One second in, when the recording is longer than two: the first frame of a capture is often the fade from a black
    // screen, and the keyframe at or before one second is a picture of the game. A shorter clip starts at its first.
    const int64_t duration_us = demuxer->duration == AV_NOPTS_VALUE ? 0 : demuxer->duration;
    if (duration_us > 2 * AV_TIME_BASE) {
        if (av_seek_frame(demuxer.get(), -1, AV_TIME_BASE, AVSEEK_FLAG_BACKWARD) >= 0) {
            avcodec_flush_buffers(context.get());
        } else {
            // The index could not place one second, which is not a refusal: the file is read from its first keyframe
            // instead, and the packet budget below is what keeps that read bounded.
            (void)av_seek_frame(demuxer.get(), -1, 0, AVSEEK_FLAG_BACKWARD);
            avcodec_flush_buffers(context.get());
        }
    }
    bool decoded = false;
    int packets_read = 0;
    while (!decoded && packets_read < kMaxDecodePackets) {
        const int read = av_read_frame(demuxer.get(), packet.get());
        if (read < 0)
            break;
        if (packet->stream_index != stream_index) {
            av_packet_unref(packet.get());
            continue;
        }
        ++packets_read;
        const int sent = avcodec_send_packet(context.get(), packet.get());
        av_packet_unref(packet.get());
        if (sent < 0)
            continue;  // a damaged packet is not the end of the file the packets after it belong to
        if (avcodec_receive_frame(context.get(), frame.get()) == 0)
            decoded = true;
    }
    if (!decoded) {
        why = "no frame arrived in " + std::to_string(packets_read) + " packets";
        return false;
    }
    if (frame->width <= 0 || frame->height <= 0 || frame->format < 0 ||
        frame->width > static_cast<int>(kMaxSourceEdge) || frame->height > static_cast<int>(kMaxSourceEdge)) {
        why = "the decoded frame is " + std::to_string(frame->width) + "x" + std::to_string(frame->height);
        return false;
    }
    uint32_t width = 0;
    uint32_t height = 0;
    FitIntoBox(box_width, box_height, static_cast<uint32_t>(frame->width), static_cast<uint32_t>(frame->height), width,
               height);
    ThumbnailImage result;
    result.width = width;
    result.height = height;
    result.pixels.resize(static_cast<size_t>(width) * height * 4);
    uint8_t* destination[4] = {result.pixels.data(), nullptr, nullptr, nullptr};
    const int destination_stride[4] = {static_cast<int>(width) * 4, 0, 0, 0};
    Scaler scaler(sws_getContext(frame->width, frame->height, static_cast<AVPixelFormat>(frame->format),
                                 static_cast<int>(width), static_cast<int>(height), AV_PIX_FMT_BGRA, SWS_BILINEAR,
                                 nullptr, nullptr, nullptr));
    if (!scaler) {
        why = "no scaler for pixel format " + std::to_string(frame->format);
        return false;
    }
    const int rows =
        sws_scale(scaler.get(), frame->data, frame->linesize, 0, frame->height, destination, destination_stride);
    if (rows != static_cast<int>(height)) {
        why = "the frame could not be scaled (rows " + std::to_string(rows) + ")";
        return false;
    }
    // swscale writes 255 into the fourth byte for a YUV source; it is written again so an RGB source that carries no
    // alpha cannot reach the PNG encoder with zeroed transparency.
    for (size_t index = 3; index < result.pixels.size(); index += 4)
        result.pixels[index] = 0xFF;
    out = std::move(result);
    return true;
}

bool FitImageIntoBox(ThumbnailImage& image, uint32_t box_width, uint32_t box_height, std::string& why) {
    if (!image.valid() || box_width == 0 || box_height == 0) {
        why = "the picture or its box has no size";
        return false;
    }
    uint32_t width = 0;
    uint32_t height = 0;
    FitIntoBox(box_width, box_height, image.width, image.height, width, height);
    if (width == image.width && height == image.height)
        return true;
    ComRef<IWICImagingFactory> factory;
    HRESULT result =
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(factory.PutTyped()));
    ComRef<IWICBitmap> bitmap;
    if (SUCCEEDED(result)) {
        result = factory->CreateBitmapFromMemory(image.width, image.height, GUID_WICPixelFormat32bppPBGRA,
                                                 image.width * 4, static_cast<UINT>(image.pixels.size()),
                                                 image.pixels.data(), bitmap.PutTyped());
    }
    ComRef<IWICBitmapScaler> scaler;
    if (SUCCEEDED(result))
        result = factory->CreateBitmapScaler(scaler.PutTyped());
    // Fant averages every source pixel a target pixel covers, so thin lines and text survive a large reduction.
    if (SUCCEEDED(result))
        result = scaler->Initialize(bitmap.get(), width, height, WICBitmapInterpolationModeFant);
    ThumbnailImage scaled;
    if (SUCCEEDED(result)) {
        scaled.width = width;
        scaled.height = height;
        scaled.pixels.resize(static_cast<size_t>(width) * height * 4);
        result = scaler->CopyPixels(nullptr, width * 4, static_cast<UINT>(scaled.pixels.size()), scaled.pixels.data());
    }
    if (FAILED(result)) {
        why = "the picture could not be scaled (" + HexResult(result) + ")";
        return false;
    }
    image = std::move(scaled);
    return true;
}

bool ResolveTransparency(ThumbnailImage& image) {
    bool any_visible = false;
    bool any_translucent = false;
    for (size_t index = 3; index < image.pixels.size(); index += 4) {
        any_visible = any_visible || image.pixels[index] != 0;
        any_translucent = any_translucent || image.pixels[index] != 0xFF;
    }
    if (any_visible)
        return any_translucent;
    for (size_t index = 3; index < image.pixels.size(); index += 4)
        image.pixels[index] = 0xFF;
    return false;
}

bool EncodeImage(const ThumbnailImage& image, bool png, const std::wstring& path, uint64_t& bytes, std::string& why) {
    bytes = 0;
    if (!image.valid()) {
        why = "the picture has no pixels";
        return false;
    }
    if (image.width > kMaxThumbnailEdge || image.height > kMaxThumbnailEdge) {
        why = "the picture is larger than this build encodes";
        return false;
    }
    {
        ComRef<IWICImagingFactory> factory;
        HRESULT result =
            CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(factory.PutTyped()));
        if (FAILED(result)) {
            why = "the picture factory could not be created (" + HexResult(result) + ")";
            return false;
        }
        // The pixels arrive as premultiplied BGRA, which is what the shell hands over and what a decoded frame is too
        // (its alpha is opaque). The converter below produces the format each encoder takes, unpremultiplying for PNG.
        ComRef<IWICBitmap> bitmap;
        result = factory->CreateBitmapFromMemory(image.width, image.height, GUID_WICPixelFormat32bppPBGRA,
                                                 image.width * 4, static_cast<UINT>(image.pixels.size()),
                                                 const_cast<BYTE*>(image.pixels.data()), bitmap.PutTyped());
        if (FAILED(result)) {
            why = "the picture could not be described to the encoder (" + HexResult(result) + ")";
            return false;
        }
        const WICPixelFormatGUID target = png ? GUID_WICPixelFormat32bppBGRA : GUID_WICPixelFormat24bppBGR;
        ComRef<IWICFormatConverter> converter;
        result = factory->CreateFormatConverter(converter.PutTyped());
        if (SUCCEEDED(result)) {
            result = converter->Initialize(bitmap.get(), target, WICBitmapDitherTypeNone, nullptr, 0.0,
                                           WICBitmapPaletteTypeCustom);
        }
        if (FAILED(result)) {
            why = "the picture could not be converted (" + HexResult(result) + ")";
            return false;
        }
        ComRef<IWICStream> stream;
        result = factory->CreateStream(stream.PutTyped());
        if (SUCCEEDED(result))
            result = stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE);
        if (FAILED(result)) {
            why = "the cache file could not be opened for writing (" + HexResult(result) + ")";
            return false;
        }
        ComRef<IWICBitmapEncoder> encoder;
        result = factory->CreateEncoder(png ? GUID_ContainerFormatPng : GUID_ContainerFormatJpeg, nullptr,
                                        encoder.PutTyped());
        if (SUCCEEDED(result))
            result = encoder->Initialize(stream.get(), WICBitmapEncoderNoCache);
        if (FAILED(result)) {
            why = "the encoder could not be started (" + HexResult(result) + ")";
            return false;
        }
        ComRef<IWICBitmapFrameEncode> frame;
        ComRef<IPropertyBag2> properties;
        result = encoder->CreateNewFrame(frame.PutTyped(), properties.PutTyped());
        if (SUCCEEDED(result))
            result = frame->Initialize(properties.get());
        if (SUCCEEDED(result))
            result = frame->SetSize(image.width, image.height);
        if (SUCCEEDED(result)) {
            WICPixelFormatGUID written = target;
            result = frame->SetPixelFormat(&written);
        }
        if (SUCCEEDED(result)) {
            // WriteSource takes the area as a mutable pointer, so it is a local rather than a constant.
            WICRect area = {0, 0, static_cast<INT>(image.width), static_cast<INT>(image.height)};
            result = frame->WriteSource(converter.get(), &area);
        }
        if (SUCCEEDED(result))
            result = frame->Commit();
        if (SUCCEEDED(result))
            result = encoder->Commit();
        if (SUCCEEDED(result))
            result = stream->Commit(STGC_DEFAULT);
        if (FAILED(result)) {
            why = "the picture could not be written (" + HexResult(result) + ")";
            return false;
        }
    }
    // The size is read after the stream is released: the encoder writes through a COM stream, and the file's recorded
    // length is only the picture's while that stream is closed.
    WIN32_FILE_ATTRIBUTE_DATA data = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) {
        why = "the cache file could not be measured (Win32 " + std::to_string(GetLastError()) + ")";
        return false;
    }
    bytes = (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
    if (bytes == 0) {
        why = "the encoder wrote no bytes";
        return false;
    }
    return true;
}

}  // namespace ce::frontend::agent
