#pragma once

// How many encoder engines an NVIDIA GPU has, and what split encoding makes of them.
//
// Split encoding (split_encode) shares each frame of HEVC and AV1 across the engines. With a single one the driver
// accepts the setting and ignores it, so only this tells from a log whether it could do anything.

#include <d3d11.h>

#include <cstdint>
#include <string>

namespace ce::media {

struct NvencEngines {
    int count = 0;  // 0: unknown, and `error` says why
    std::string error;
    double askedMs = 0.0;
};

// Asks the driver through a session of its own, which is closed again. Call it before the recording's encoder opens:
// the driver limits how many sessions may be open at once.
NvencEngines QueryNvencEngines(ID3D11Device* device);

// For the log. `splitMode` is NVENC's NV_ENC_SPLIT_ENCODE_MODE, which FFmpeg's split_encode_mode holds.
std::string DescribeNvencEngines(const NvencEngines& engines, int64_t splitMode);

}  // namespace ce::media
