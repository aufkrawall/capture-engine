// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The picture producers behind the agent's thumbnail op (llm-wiki/webui-agent.md, "The wire: thumbnail").
//
// The op answers one image for one media file, and three steps make that image: the shell's own thumbnail, the
// keyframe decode that stands in when the shell has none, and the encoder that writes whichever of the two arrived as
// PNG or JPEG. Each is a free function here rather than a branch inside the body, because the body's decision tree is
// what its tests drive over injected doubles and these three are the parts that need a desktop, a decoder and a
// picture encoder. They take and return the one layout a producer can hand over (ThumbnailImage below), so the shell's
// DIB and the decoder's frame reach the encoder through the same contract.
//
// The shell first, and only a thumbnail: IShellItemImageFactory::GetImage is given SIIGBF_THUMBNAILONLY, so a file with
// no thumbnail provider is answered with nothing rather than with its icon. An icon would be a picture of a file type
// by way of the file's extension, which is the one thing a Library tile must not show as if it were a frame of the
// recording. SIIGBF_BIGGERSIZEOK lets a provider return the size it already has instead of resampling twice (the
// body scales whatever arrives down to the box), and SIIGBF_RESIZETOFIT keeps the aspect the provider reports.
//
// The fallback decodes, and reads as little as it can: the nearest keyframe at or before one second (or the start, for
// a clip shorter than two), the first frame the decoder produces for it, and no further packet once one has arrived.
// Its budget is a packet count rather than a duration, because a count is what keeps a damaged file from making the op
// read forever, and the reason it can seek at all is the recording's own index: a file whose index was cut away (the
// crash-safe muxer's shape) still decodes from its first keyframe, which is the seek a zero target performs anyway.
//
// JPEG for every opaque picture and PNG for one with transparency, which only PNG keeps (a shell thumbnail of an icon
// or of a picture with holes in it): a JPEG is a tenth of the bytes, and the cache this feeds is capped, so the smaller
// encoding is the one that fits more recordings. The choice is the body's (it knows which producer answered, and
// ResolveTransparency says what the pixels hold); `png` here is which encoder to run, never a guess.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ce::frontend::agent {

// One picture as a producer hands it over: straight-alpha BGRA with rows top down and no padding between them, so the
// stride is width * 4 and the buffer is exactly width * height * 4 bytes.
struct ThumbnailImage {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<uint8_t> pixels;

    bool valid() const {
        return width > 0 && height > 0 && static_cast<uint64_t>(width) * height * 4 == pixels.size();
    }
};

// The largest picture a producer may hand back, and the largest the body will encode. It bounds the buffer this process
// allocates from a file's own header, and the box a page may ask for is far below it.
constexpr uint32_t kMaxThumbnailEdge = 4096;
// The widest source frame a decode will scale down: 8K is 7680, so this is headroom for a future recording rather than
// a limit one meets today. It exists so a container claiming 60000x60000 is refused before a scaler is built for it.
constexpr uint32_t kMaxSourceEdge = 16384;
// The packets one decode may read for one picture: about ten seconds of a 24 fps file, which is more than the distance
// between two keyframes of anything this recorder writes and still a number a damaged file cannot exceed.
constexpr int kMaxDecodePackets = 240;

// The shell's thumbnail of `path`, fitted into the `box_width` x `box_height` box. False with `why` (a fragment for the
// log, never a path) when the shell has none, which is the documented answer for a file whose type has no thumbnail
// provider: the caller then decodes.
bool ShellThumbnail(const std::wstring& path, uint32_t box_width, uint32_t box_height, ThumbnailImage& out,
                    std::string& why);

// The first picture at or before the keyframe nearest one second into `path`, scaled down to fit the box and never
// scaled up. False with `why` when the file has no video stream this build decodes or no frame arrived inside the
// packet budget.
bool DecodeKeyframe(const std::wstring& path, uint32_t box_width, uint32_t box_height, ThumbnailImage& out,
                    std::string& why);

// Scales `image` down to fit the box with its own aspect, never up. A picture that already fits is left as it is. Both
// producers may answer more than the box: the shell hands back the size it has stored, and written at that size one
// 320-pixel tile cost 650 KB of cache (measured 2026-12-22) where the box's own size costs a few dozen.
bool FitImageIntoBox(ThumbnailImage& image, uint32_t box_width, uint32_t box_height, std::string& why);

// Whether any pixel lets the background through, which is what decides between PNG and JPEG. A picture whose alpha is 0
// everywhere is one from a provider that wrote no alpha at all (a 24-bit bitmap in a 32-bit surface): it is opaque, and
// its alpha is written as 255 here so no encoder reads it as an empty picture.
bool ResolveTransparency(ThumbnailImage& image);

// Writes `image` at `path`, PNG when `png` and JPEG otherwise, and answers its size on disk in `bytes`. False with
// `why` when the file could not be written or the picture is not one the encoder takes.
bool EncodeImage(const ThumbnailImage& image, bool png, const std::wstring& path, uint64_t& bytes, std::string& why);

// The picture's own size from its header: PNG's IHDR chunk or the first JPEG frame header. `head` is the start of the
// file, and a head too short, of another format, or holding a zero dimension answers false. It is what a cache hit
// reads instead of decoding the image again, and it doubles as the check that the cached file really is the picture its
// name claims.
bool ReadImageSize(std::string_view head, uint32_t& width, uint32_t& height);

}  // namespace ce::frontend::agent
