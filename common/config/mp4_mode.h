#pragma once

// [Output] mp4_mode: how an mp4 or mov recording is written. MKV ignores it.
//
// hybrid      fragments while recording, a regular file at stop. An interruption leaves the fragments, which the
//             recording recovery repairs; a finished file has the index, lengths and exact track ends of a regular one.
// regular     one index, written at stop. An interruption leaves nothing readable.
// fragmented  stays in fragments. Repairable too, but it has no full index and cannot state its exact end.
//
// The muxer options behind each one are in mediaengine/mux/crash_safe_muxing.h.

#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>

namespace ce::config {

enum class Mp4Mode : uint8_t { kHybrid, kRegular, kFragmented };

inline constexpr Mp4Mode kDefaultMp4Mode = Mp4Mode::kHybrid;

inline const char* Mp4ModeName(Mp4Mode mode) {
    switch (mode) {
        case Mp4Mode::kRegular:
            return "regular";
        case Mp4Mode::kFragmented:
            return "fragmented";
        case Mp4Mode::kHybrid:
            break;
    }
    return "hybrid";
}

// False for text that names no mode; `mode` is left alone then.
inline bool ParseMp4Mode(std::string_view text, Mp4Mode* mode) {
    std::string folded(text);
    for (char& ch : folded)
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    for (const Mp4Mode candidate : {Mp4Mode::kHybrid, Mp4Mode::kRegular, Mp4Mode::kFragmented}) {
        if (folded == Mp4ModeName(candidate)) {
            if (mode)
                *mode = candidate;
            return true;
        }
    }
    return false;
}

}  // namespace ce::config
