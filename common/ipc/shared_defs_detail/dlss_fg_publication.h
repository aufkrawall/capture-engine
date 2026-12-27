#pragma once

#include <cstdint>

// What a hooked process says about DLSS frame generation (SharedMemoryLayout::DLSSState), packed into one value.

namespace ce::dlss_fg_publication {

struct Snapshot {
    uint32_t publisherPid = 0;
    bool belongsToProcessTree = false;
    bool active = false;
    int32_t multiplier = 0;
};

inline constexpr uint32_t MakePayload(bool active, int32_t multiplier) {
    return active ? 1u | ((static_cast<uint32_t>(multiplier) & 0xFFu) << 8) : 0u;
}

inline constexpr bool Active(uint32_t payload) {
    return (payload & 1u) != 0;
}

inline constexpr int32_t Multiplier(uint32_t payload) {
    return Active(payload) ? static_cast<int32_t>((payload >> 8) & 0xFFu) : 0;
}

}  // namespace ce::dlss_fg_publication
