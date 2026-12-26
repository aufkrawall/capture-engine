#pragma once

#include <atomic>
#include <cstdint>

namespace ce::video {

// The colour contract of an output that is open: HDR or SDR and its bit depth, which its stream header states. A
// source that changes afterwards (HDR switched in the game or in Windows, another storage precision) is converted
// into it. Set by the encoder thread and read by the capture thread too, which prepares frames for the encoder.
class OutputColorContract {
public:
    void Commit(bool hdr, bool tenBit) {
        state_.store(kCommitted | (hdr ? kHdr : 0u) | (tenBit ? kTenBit : 0u), std::memory_order_release);
    }
    void Clear() { state_.store(0, std::memory_order_release); }
    bool Committed() const { return (state_.load(std::memory_order_acquire) & kCommitted) != 0; }

    // What a source that asks for `wanted` gets.
    bool Hdr(bool wanted) const { return Resolve(kHdr, wanted); }
    bool TenBit(bool wanted) const { return Resolve(kTenBit, wanted); }

private:
    static constexpr uint32_t kCommitted = 1u;
    static constexpr uint32_t kHdr = 2u;
    static constexpr uint32_t kTenBit = 4u;

    bool Resolve(uint32_t flag, bool wanted) const {
        const uint32_t state = state_.load(std::memory_order_acquire);
        return (state & kCommitted) != 0 ? (state & flag) != 0 : wanted;
    }

    std::atomic<uint32_t> state_{0};
};

}  // namespace ce::video
