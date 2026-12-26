#pragma once

// encoder=auto on real hardware (llm-wiki/encoder-auto-selection.md): which
// encoder of encoder_auto_select.h's ranking actually opens on a given GPU.
//
// A candidate is first checked against the configured output contract without
// touching the GPU (FFmpeg build, pixel format, container, the encoder option
// plan's own errors such as 10-bit H.264 on AMF), then opened for real with the
// option plan on a private D3D11 device of that adapter - the same hardware
// frames route (D3D11, or Quick Sync derived from D3D11) the encoder uses.
// Open results are cached per adapter for the process lifetime, so a GPU is
// probed once, not per recording.

#include <windows.h>

#include <map>
#include <string>
#include <vector>

#include "common/config/config.h"
#include "common/config/encoder_auto_request.h"

struct ID3D11Device;

namespace ce::media {

// Whether bit_depth=auto may follow a 10-bit SDR source (VideoEncoder::ResolveEncoderTenBit). The settings alone rule
// out some encoders (ce::video::TenBitRefusal); this is what the graphics card said about the others.
struct EncoderTenBitAnswer {
    std::string encoder;         // the one asked about on `adapter`; empty: none yet
    LUID adapter = {};
    bool refused = false;        // it opens, but only with 8-bit
    bool slotsAre10Bit = false;  // the retained reservoir was laid out for 10-bit output
};

// One VideoEncoder's auto request and what it was resolved for.
struct AutoEncoderBinding {
    std::string request;                // "auto", "h264_auto", ...; empty for a concrete encoder
    bool resolved = false;              // `adapter` holds the GPU of the current resolution
    LUID adapter = {};
    std::vector<std::string> excluded;  // candidates whose real open failed on `adapter`
    EncoderTenBitAnswer tenBit;         // also for a concrete encoder
};

struct AutoEncoderResolution {
    std::string encoder;  // empty: no candidate is usable on the adapter
    bool tenBit = false;  // it opened with 10-bit; false also when 10-bit was not asked for
    std::string log;      // one line describing the decision
};

// The encoder each auto request last resolved to in one media pipeline (owned by its
// MediaEngineInstance). Requests are compared case-insensitively. Accessed under the probe
// mutex inside encoder_auto_probe.cpp.
class AutoEncoderLastResolutions {
public:
    void Remember(const std::string& request, const std::string& encoder);
    // False when nothing was remembered for `request`; `encoder` is then untouched.
    bool Recall(const std::string& request, std::string* encoder) const;

private:
    std::map<std::string, std::string> byRequest_;  // lowercased request -> encoder
};

// Resolves `request` for the adapter `luid` and the output contract in
// `config` (bit depth, chroma, colour space, container, backend options),
// skipping `excluded` candidates. A chosen encoder is remembered in `lastResolutions`.
AutoEncoderResolution ResolveAutoEncoderForAdapter(const std::string& request, const LUID& luid,
                                                   const VideoConfig& config,
                                                   AutoEncoderLastResolutions& lastResolutions,
                                                   const std::vector<std::string>& excluded = {});

// Whether the concrete `encoder` records 10-bit SDR on the adapter with `config`: `tenBit` when it opens so, false with
// an `encoder` when it only opens with 8-bit, and no encoder when it does not open at all, which says nothing. Uses
// the cache above.
AutoEncoderResolution ProbeEncoderTenBitSdr(const std::string& encoder, const LUID& luid, const VideoConfig& config);

// A concrete name for `request` before the encode GPU is known, without a
// probe: the last resolution of the same request in this pipeline, else the
// best compiled-in candidate for the vendor of the first high-performance GPU.
std::string ProvisionalAutoEncoder(const std::string& request, const AutoEncoderLastResolutions& lastResolutions);

bool AdapterLuidOfDevice(ID3D11Device* device, LUID* luid);

inline bool SameAdapterLuid(const LUID& lhs, const LUID& rhs) {
    return lhs.LowPart == rhs.LowPart && lhs.HighPart == rhs.HighPart;
}

}  // namespace ce::media
