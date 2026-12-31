#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace ce::swapchain_destruction {

// Independently owned context for one ID3DDestructionNotifier registration on a wrapped
// swapchain.
//
// DXGI keeps the raw pData pointer of a registration until the real swapchain is destroyed
// (the callback fires once) or the registration is unregistered. The wrapper that registered
// it can die first: on the final-Release path the wrapper destructor deliberately skips
// UnregisterDestructionCallback (unregistering there can trip DXGI internal debug breakpoints
// in games that combine Streamline/FFX/third-party overlays during startup), and a foreign
// overlay (RTSS/Steam) can hold references that pin the real chain past the wrapper's
// deletion. The chain's eventual destruction then dispatches the still-registered callback.
// With pData = the raw wrapper pointer that is a use-after-free; this context turns it into
// a safe no-op while a callback firing during the wrapper's lifetime keeps its behavior.
//
// Two parties hold the context, counted on one atomic:
// - the wrapper, from registration until its destructor invalidates the target and drops the
//   hold (ReleaseWrapperHold);
// - the DXGI registration, until the callback fires (Dispatch drops the hold) or the
//   destructor's unregister succeeds (ReleaseWrapperHold(registrationGone=true) drops it).
//   The two are mutually exclusive: the unregister path still holds references on the chain,
//   so the chain cannot be destroying (no dispatch) while it runs, and a callback that fired
//   earlier nulls the wrapper's real-chain pointer, which makes the destructor skip the
//   unregister. The context deletes itself when the last hold drops.
//
// Race protocol between Dispatch (DXGI's thread) and the wrapper destructor:
// - Dispatch checks the invalidated flag under the context mutex and, while the target is
//   still valid, counts itself in flight before running the body.
// - Invalidate() sets the flag under the same mutex and then waits until no body is in
//   flight. After it returns, no Dispatch body can still be using the target, so the
//   wrapper's memory can be freed; bodies that start later see the flag and never touch the
//   target.
// - The body runs WITHOUT the context mutex held (it takes the wrapper's own resource
//   lock), so a Present holding that lock delays only the body, never the invalidation.
//   The drain wait ends when the body finishes - a deterministic handoff, not a timing
//   assumption.
// - The hold drops are plain atomic fetch_sub; whichever party drops last deletes the
//   context, and neither touches it afterwards.
//
// A context whose registration is never unregistered and whose chain stays pinned until
// process exit lives until then - the same lifetime as the chain itself, and unavoidable
// without unregistering.
template <typename Target>
class CallbackContext {
public:
    explicit CallbackContext(Target* target) : target_(target) {
        liveContexts_.fetch_add(1, std::memory_order_relaxed);
    }

    CallbackContext(const CallbackContext&) = delete;
    CallbackContext& operator=(const CallbackContext&) = delete;

    // DXGI dispatch entry: runs body(target) once while the target is provably alive, or not
    // at all once the wrapper invalidated the context. Drops the registration's hold before
    // returning in both cases; that drop can delete the context, so nothing may touch it
    // afterwards. Returns whether the body ran.
    template <typename Body>
    bool Dispatch(Body&& body) {
        Target* target = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!invalidated_) {
                ++inFlight_;
                target = target_;
            }
        }
        if (target) {
            body(target);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (--inFlight_ == 0) {
                    drained_.notify_all();
                }
            }
        }
        ReleaseHold();
        return target != nullptr;
    }

    // Wrapper destructor, first step: invalidate the target and wait for any in-flight
    // Dispatch body to finish. After this returns no callback body can touch the target
    // anymore, so the wrapper's memory can be freed.
    void Invalidate() {
        std::unique_lock<std::mutex> lock(mutex_);
        invalidated_ = true;
        target_ = nullptr;
        drained_.wait(lock, [this] { return inFlight_ == 0; });
    }

    // Wrapper destructor, last step: drop the wrapper's hold, and the registration's hold too
    // when the registration is gone for good (the destructor unregistered the callback
    // successfully, or registration never happened). This call can delete the context;
    // nothing may touch it afterwards.
    void ReleaseWrapperHold(bool registrationGone) {
        if (registrationGone) {
            ReleaseHold();
        }
        ReleaseHold();
    }

    // Test-only observation of how many contexts are alive (same pattern as
    // swapchain_liveness::NoteCount).
    static uint32_t LiveCountForTesting() {
        return liveContexts_.load(std::memory_order_relaxed);
    }

    // Test-only: observe the invalidated state under the mutex. Invalidate() holds the mutex
    // from publishing the flag until it blocks in the drain wait, so observing true proves
    // the drain is actively waiting for an in-flight body - the handshake the race test
    // synchronizes on.
    bool InvalidatedForTesting() {
        std::lock_guard<std::mutex> lock(mutex_);
        return invalidated_;
    }

private:
    ~CallbackContext() {
        liveContexts_.fetch_sub(1, std::memory_order_relaxed);
    }

    void ReleaseHold() {
        if (holds_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            delete this;
        }
    }

    std::mutex mutex_;
    std::condition_variable drained_;
    Target* target_;
    bool invalidated_ = false;
    int inFlight_ = 0;
    std::atomic<int> holds_{2};  // wrapper + DXGI registration
    static std::atomic<uint32_t> liveContexts_;
};

template <typename Target>
std::atomic<uint32_t> CallbackContext<Target>::liveContexts_{0};

}  // namespace ce::swapchain_destruction
