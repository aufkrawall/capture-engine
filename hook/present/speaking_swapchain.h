#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>

namespace ce {

// Which of several swapchains speaks for a process: a tool window beside the game presents SDR in turn with it. A
// picture at least as large speaks at once. A smaller one does when it presents twice without the larger one in
// between, which is what a game does that has lowered its resolution or closed its window.
class SpeakingSwapchain {
public:
    // Called with every present; `swapchain` is a handle or address and never 0.
    bool Speaks(uint64_t swapchain, uint64_t pixels) {
        if (current_.load(std::memory_order_acquire) == swapchain &&
            pixels_.load(std::memory_order_relaxed) == pixels) {
            if (challenger_.load(std::memory_order_relaxed) != 0)
                challenger_.store(0, std::memory_order_relaxed);
            return true;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (current_.load(std::memory_order_relaxed) != swapchain &&
            pixels < pixels_.load(std::memory_order_relaxed) &&
            challenger_.exchange(swapchain, std::memory_order_relaxed) != swapchain) {
            return false;
        }
        pixels_.store(pixels, std::memory_order_relaxed);
        challenger_.store(0, std::memory_order_relaxed);
        current_.store(swapchain, std::memory_order_release);
        return true;
    }

private:
    std::atomic<uint64_t> current_{0};
    std::atomic<uint64_t> pixels_{0};  // of the current one
    std::atomic<uint64_t> challenger_{0};
    std::mutex mutex_;
};

}  // namespace ce
