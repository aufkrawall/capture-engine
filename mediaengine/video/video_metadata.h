#pragma once

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavcodec/codec_par.h>
#include <libavutil/frame.h>
}

namespace ce::video_metadata {

inline constexpr int kDefaultHdrNominalPeakNits = 1000;
inline constexpr int kMinHdrNominalPeakNits = 100;
inline constexpr int kMaxHdrNominalPeakNits = 10000;

int ClampHdrNominalPeakNits(int nominalPeakNits);

// Screen capture has no source mastering-display or measured content-light
// metadata after desktop composition. These helpers publish one explicit,
// configurable nominal compatibility contract consistently to the encoder,
// frames, and container instead of inventing independent values per backend.
int AddNominalHdrMetadataToCodecContext(AVCodecContext* codec, int nominalPeakNits);
int AddNominalHdrMetadataToFrame(AVFrame* frame, int nominalPeakNits);
int AddNominalHdrMetadataToCodecParameters(AVCodecParameters* parameters, int nominalPeakNits);

// True for codecs whose bitstream headers carry explicit color/range/chroma
// siting normalized by CE's bundled FFmpeg metadata BSFs (H.264, HEVC, AV1).
bool SupportsCodecColorHeaderNormalization(AVCodecID codecId);

// Rewrite global-header extradata for both SDR and HDR streams so coded color,
// range, and 4:2:0 chroma siting match the pixels regardless of encoder backend
// (NVENC, AMF, QSV, MF) or container (including MP4, which has no chroma-siting
// container box). No persistent per-frame bitstream filter is retained.
// On failure `parameters` are as they were.
int NormalizeCodecColorExtradata(AVCodecParameters* parameters, AVRational timeBase);

// Normalize packet-carried headers when needed:
//   - packets carrying AV_PKT_DATA_NEW_EXTRADATA (e.g. QSV AV1's deferred
//     sequence header on the first packet), and
//   - AV1 packets containing any in-band OBU_SEQUENCE_HEADER (keyframes,
//     intra-only, switch, or repeated headers) that disagrees with `parameters`.
// Ordinary packets bypass the bitstream filter completely; matching AV1
// packets (such as patched av1_nvenc keyframes) also return 0 with no BSF
// allocation. On failure `packet` is as it was.
int NormalizePacketColorMetadata(AVPacket* packet, const AVCodecParameters* parameters, AVRational timeBase);

}  // namespace ce::video_metadata
