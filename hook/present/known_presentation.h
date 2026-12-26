#pragma once

#include "presentation_color.h"

#include <atomic>
#include <cstdint>

namespace ce::presentation_color {

// What the game's swapchain presents, for everything that is drawn into other textures on its way: the overlay under
// frame generation, and FSR's screenshots. A 10-bit swapchain whose colour space Capture Engine could not see says
// nothing. One that replaces another in the same window goes on with what was known, as a runtime does when it puts its
// own in place of the game's; in another window nothing is known.
class KnownPresentation {
public:
    struct State {
        bool known = false;
        bool hdr = false;
        int colorSpace = -1;  // DXGI_COLOR_SPACE_TYPE; -1: none was set
        uint32_t window = 0;

        bool operator==(const State&) const = default;
    };

    State Get() const {
        return Unpack(state_.load(std::memory_order_acquire));
    }
    // A swapchain in `window` presents `contract`. Returns the state from now on; `before` receives the one until now.
    State Observe(uint32_t window, const PresentationContract& contract, int colorSpace, State* before = nullptr) {
        const bool says = contract.encoding != Encoding::Unsupported &&
                          (contract.encoding == Encoding::LinearScRgb || !contract.colorSpaceUnknown);
        uint64_t current = state_.load(std::memory_order_acquire);
        for (;;) {
            const State was = Unpack(current);
            State now = was;
            if (says)
                now = {true, IsHDR(contract.encoding), colorSpace, window};
            else if (window != 0 && window != was.window)
                now = {false, false, -1, window};
            const uint64_t next = Pack(now);
            if (next == current || state_.compare_exchange_weak(current, next, std::memory_order_acq_rel)) {
                if (before)
                    *before = was;
                return now;
            }
        }
    }
    void Forget() {
        state_.store(0, std::memory_order_release);
    }

private:
    static uint64_t Pack(const State& state) {
        return (static_cast<uint64_t>(state.window) << 32) | (static_cast<uint64_t>(state.colorSpace + 1) & 0xFFFF) << 8 |
               (state.hdr ? 2u : 0u) | (state.known ? 1u : 0u);
    }
    static State Unpack(uint64_t value) {
        return {(value & 1) != 0, (value & 2) != 0, static_cast<int>((value >> 8) & 0xFFFF) - 1,
                static_cast<uint32_t>(value >> 32)};
    }

    std::atomic<uint64_t> state_{0};  // one word: a reader never combines two swapchains
};

}  // namespace ce::presentation_color
