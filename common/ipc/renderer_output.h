#pragma once

#include <cstdint>

// What the sensor service knows about a game's separate renderer process (display_timing_presenters.h): how often it
// presents, and which frame generator it has loaded. The hook runs in the game and never sees either; it knows the
// game's own frames, and the two rates together say whether, and how many, frames are generated.
//
// One 64-bit value, so a reader never pairs the rate of one measurement with the generator of another.

namespace ce::renderer_output {

enum class Generator : uint8_t {
    None = 0,  // no known generator is loaded, or the process could not be asked
    Dlss = 1,
    Fsr = 2,
    Xe = 3,
    Several = 4,  // more than one, and nothing says which of them works
};

struct Report {
    uint32_t presentsPer1000s = 0;
    Generator generator = Generator::None;
    // Changes with every measurement, never 0: a value of 0 means there is no separate renderer.
    uint32_t sequence = 0;
};

inline constexpr uint32_t kSequenceMask = 0x00FF'FFFFu;

constexpr uint32_t NextSequence(uint32_t sequence) {
    const uint32_t next = (sequence + 1) & kSequenceMask;
    return next == 0 ? 1 : next;
}

constexpr uint64_t Encode(const Report& report) {
    return (static_cast<uint64_t>(report.sequence & kSequenceMask) << 40) |
           (static_cast<uint64_t>(report.generator) << 32) | report.presentsPer1000s;
}

constexpr Report Decode(uint64_t value) {
    const auto generator = static_cast<uint8_t>(value >> 32);
    return {static_cast<uint32_t>(value),
            generator <= static_cast<uint8_t>(Generator::Several) ? static_cast<Generator>(generator) : Generator::None,
            static_cast<uint32_t>(value >> 40)};
}

}  // namespace ce::renderer_output
