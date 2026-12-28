#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace ce {

// Which of several swapchains speaks for a process: a tool window beside the game presents SDR in turn with it. A
// picture at least as large speaks at once. A smaller one does when it presents twice without the larger one in
// between, which is what a game does that has lowered its resolution or closed its window.
class SpeakingSwapchain {
public:
    // One of the same size: DXGI shows one swapchain under several addresses, which all have to speak. Where a swapchain
    // has one name it is another window, and has to wait like a smaller one.
    enum class SameSize : uint8_t { kSpeaks, kWaits };

    explicit SpeakingSwapchain(SameSize sameSize = SameSize::kSpeaks) noexcept : sameSize_(sameSize) {}

    // `swapchain` is a handle or address and never 0. Several sites report one Present (capture and overlay), so a call
    // is no Present: `presentOf()` says which one of the swapchain this is, with a number that only that Present has.
    // It is asked only where that decides, and never while this holds its lock.
    template <typename PresentOf>
    bool Speaks(uint64_t swapchain, uint64_t pixels, PresentOf&& presentOf, uintptr_t window = 0,
                bool (*visible)(uintptr_t) = nullptr) {
        if (current_.load(std::memory_order_acquire) == swapchain &&
            pixels_.load(std::memory_order_relaxed) == pixels) {
            if (challenged_.load(std::memory_order_relaxed))
                challenged_.store(false, std::memory_order_relaxed);
            return true;
        }
        const uint64_t present = presentOf();
        std::unique_lock<std::mutex> lock(mutex_);
        return EvaluateLocked(lock, swapchain, pixels, present, window, visible, /*commit=*/true);
    }

    // Read-only candidate check before the driver's Present call. Ownership and challenger history move only in
    // CommitPresent once that Present succeeds, so a failed replacement never displaces a live swapchain.
    template <typename PresentOf>
    bool MayPresent(uint64_t swapchain, uint64_t pixels, PresentOf&& presentOf, uint64_t& presentOut,
                    uintptr_t window = 0, bool (*visible)(uintptr_t) = nullptr) const {
        presentOut = 0;
        if (current_.load(std::memory_order_acquire) == swapchain &&
            pixels_.load(std::memory_order_relaxed) == pixels) {
            return true;
        }
        presentOut = presentOf();
        std::unique_lock<std::mutex> lock(mutex_);
        return EvaluateLocked(lock, swapchain, pixels, presentOut, window, visible, /*commit=*/false);
    }

    // Confirms a Present that succeeded. Returns whether `swapchain` now speaks for the process.
    // `becameSpeaker`, when non-null, is set true only when ownership moved onto `swapchain`.
    bool CommitPresent(uint64_t swapchain, uint64_t pixels, uint64_t present, uintptr_t window = 0,
                       bool (*visible)(uintptr_t) = nullptr, bool* becameSpeaker = nullptr) {
        if (becameSpeaker)
            *becameSpeaker = false;
        if (current_.load(std::memory_order_acquire) == swapchain &&
            pixels_.load(std::memory_order_relaxed) == pixels) {
            if (challenged_.load(std::memory_order_relaxed))
                challenged_.store(false, std::memory_order_relaxed);
            return true;
        }
        std::unique_lock<std::mutex> lock(mutex_);
        return EvaluateLocked(lock, swapchain, pixels, present, window, visible, /*commit=*/true, becameSpeaker);
    }

    // Asked without a present: whether no other one speaks.
    bool MaySpeak(uint64_t swapchain) const {
        const uint64_t current = current_.load(std::memory_order_acquire);
        return current == 0 || current == swapchain;
    }

    // It has been destroyed or replaced. The next one that presents need not wait for it.
    // Returns whether this ended the swapchain that was speaking for the process.
    bool Ended(uint64_t swapchain) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (swapchain != 0 && current_.load(std::memory_order_relaxed) == swapchain) {
            current_.store(0, std::memory_order_release);
            pixels_.store(0, std::memory_order_relaxed);
            window_ = 0;
            challenged_.store(false, std::memory_order_relaxed);
            challengers_ = {};
            return true;
        }
        return false;
    }

    // What the process is said to present belongs to the swapchain that speaks. `publish` runs only while `swapchain` does,
    // and never in between the end of one that spoke and its `withdraw`: the replacement of a destroyed swapchain can
    // present on another thread at that moment, and what it had just published was withdrawn.
    template <typename Publish>
    bool PublishIfSpeaking(uint64_t swapchain, Publish&& publish) {
        std::lock_guard<std::mutex> lock(publicationMutex_);
        if (swapchain == 0 || current_.load(std::memory_order_acquire) != swapchain)
            return false;
        publish();
        return true;
    }
    template <typename Withdraw>
    bool Ended(uint64_t swapchain, Withdraw&& withdraw) {
        std::lock_guard<std::mutex> lock(publicationMutex_);
        if (!Ended(swapchain))
            return false;
        withdraw();
        return true;
    }
    // For one that ended earlier and whose report was left in place for its replacement.
    template <typename Withdraw>
    bool WithdrawIfNobodySpeaks(Withdraw&& withdraw) {
        std::lock_guard<std::mutex> lock(publicationMutex_);
        if (current_.load(std::memory_order_acquire) != 0)
            return false;
        withdraw();
        return true;
    }

private:
    // Several smaller ones can take turns, one of them under two addresses (a runtime's proxy and what it wraps).
    struct Challenger {
        uint64_t swapchain = 0;
        uint64_t present = 0;
    };

    bool EvaluateLocked(std::unique_lock<std::mutex>& lock, uint64_t swapchain, uint64_t pixels, uint64_t present,
                        uintptr_t window, bool (*visible)(uintptr_t), bool commit,
                        bool* becameSpeaker = nullptr) const {
        const uint64_t current = current_.load(std::memory_order_relaxed);
        const uint64_t currentPixels = pixels_.load(std::memory_order_relaxed);
        // WSI knows when a swapchain ends. A faster tool window can present arbitrarily often
        // between game frames. Only a replacement in the same window may infer a resize that way.
        // When neither swapchain names a window, fall back to size and two distinct Presents.
        if (visible && current && current != swapchain && (!window || window != window_) && (window || window_)) {
            const uintptr_t previous = window_;
            lock.unlock();
            const bool canReplace = (!window || visible(window)) &&
                                    (pixels > currentPixels || (previous && !visible(previous)));
            if (!canReplace)
                return false;
            lock.lock();
            if (current_.load(std::memory_order_relaxed) != current || window_ != previous)
                return false;
        }
        if (current != 0 && current != swapchain &&
            (pixels < currentPixels || (pixels == currentPixels && sameSize_ == SameSize::kWaits))) {
            if (commit ? !const_cast<SpeakingSwapchain*>(this)->PresentedTwice(swapchain, present)
                       : !HasPresentedBefore(swapchain, present)) {
                return false;
            }
        }
        if (commit) {
            auto* self = const_cast<SpeakingSwapchain*>(this);
            if (becameSpeaker)
                *becameSpeaker = current != swapchain;
            self->window_ = window;
            self->pixels_.store(pixels, std::memory_order_relaxed);
            self->challenged_.store(false, std::memory_order_relaxed);
            self->current_.store(swapchain, std::memory_order_release);
        }
        return true;
    }

    bool HasPresentedBefore(uint64_t swapchain, uint64_t present) const {
        if (!challenged_.load(std::memory_order_relaxed))
            return false;
        for (const Challenger& known : challengers_) {
            if (known.swapchain == swapchain)
                return known.present != present;
        }
        return false;
    }

    bool PresentedTwice(uint64_t swapchain, uint64_t present) {
        if (!challenged_.exchange(true, std::memory_order_relaxed))
            challengers_ = {};  // the current one has presented since
        for (const Challenger& known : challengers_) {
            if (known.swapchain == swapchain)
                return known.present != present;
        }
        challengers_[nextChallenger_++ % challengers_.size()] = {swapchain, present};
        return false;
    }

    const SameSize sameSize_;
    std::atomic<uint64_t> current_{0};
    std::atomic<uint64_t> pixels_{0};        // of the current one
    std::atomic<bool> challenged_{false};    // a smaller one has presented since the current one did
    std::mutex publicationMutex_;  // taken before mutex_
    mutable std::mutex mutex_;
    uintptr_t window_ = 0;
    std::array<Challenger, 4> challengers_{};
    size_t nextChallenger_ = 0;
};

}  // namespace ce
