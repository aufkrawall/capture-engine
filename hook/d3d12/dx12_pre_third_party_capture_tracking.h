#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

#include "common/overlay/third_party_capture_policy.h"

// State and pure decisions behind third-party overlay capture exclusion
// (dx12_pre_third_party_capture.cpp).
//
// Kept free of D3D12/DXGI types so the bounded command-list registry, the active
// output tracking, the per-frame coordination and the submit gate can be tested
// without a device.
//
// The exclusion trigger meets the back buffer in its presented state: an overlay
// submits its own command list inside a Present call, after the application
// transitioned the back buffer to PRESENT and before the overlay's own barriers
// run. That is the only window in which D3D12's capture copy (PRESENT ->
// COPY_SOURCE -> PRESENT) and the post-process pass (PRESENT -> ... -> PRESENT)
// are correct, so the gate below refuses anything outside it.
//
// One injection order only. With CE's Present view above the foreign chain -
// including its own swapchain wrapper's Present - CE's ProcessFrame runs before the
// overlay draws, so the Present site's capture is already free of overlay pixels and
// a pre-overlay copy would duplicate it. The trigger therefore requires CE to be
// intercepted *below* the foreign chain, where every foreign overlay draws before
// CE's DetourPresent for that frame: ProcessFrame is then after all of them and
// before the next frame's overlays, which is what makes the per-frame marks and
// their reset at the next ProcessFrame correct.

namespace ce::dx12_pre_third_party_capture {

// Bounded set of command lists created by third-party overlay modules.
//
// Bounded and overwrite-on-wrap because the registry must never allocate or grow
// on a game's command-list creation path. A list that fell out of the window is
// covered by the caller classification instead, which needs no registry.
class CommandListRegistry {
public:
    static constexpr size_t kCapacity = 128;

    void Note(const void* list) {
        if (!list)
            return;
        std::lock_guard<std::mutex> lock(mutex_);
        // Re-noting a tracked list must not consume a slot: some overlays create
        // one list and reset/submit it every frame.
        for (size_t i = 0; i < count_; ++i) {
            if (slots_[i] == list)
                return;
        }
        slots_[next_] = list;
        next_ = (next_ + 1) % kCapacity;
        if (count_ < kCapacity)
            ++count_;
    }

    void Clear() {
        std::lock_guard<std::mutex> lock(mutex_);
        for (size_t i = 0; i < kCapacity; ++i)
            slots_[i] = nullptr;
        next_ = 0;
        count_ = 0;
    }

    // Forgets `list` when it is tracked: a caller that is not an overlay module created a list at
    // that address, so the record belonged to an object that is gone and keeping it would make the
    // game's own submission look like an overlay's.
    bool Forget(const void* list) {
        if (!list)
            return false;
        std::lock_guard<std::mutex> lock(mutex_);
        for (size_t i = 0; i < count_; ++i) {
            if (slots_[i] != list)
                continue;
            // The window is a prefix, and next_ == count_ in it: the entry after the hole fills it
            // and the last slot becomes the next write position.
            slots_[i] = slots_[count_ - 1];
            slots_[count_ - 1] = nullptr;
            --count_;
            next_ = count_;
            return true;
        }
        return false;
    }

    bool Contains(const void* list) const {
        if (!list)
            return false;
        std::lock_guard<std::mutex> lock(mutex_);
        for (size_t i = 0; i < count_; ++i) {
            if (slots_[i] == list)
                return true;
        }
        return false;
    }

    // Whether any list of a submitted batch was created by an overlay module.
    bool ContainsAny(const void* const* lists, size_t count) const {
        if (!lists || count == 0)
            return false;
        std::lock_guard<std::mutex> lock(mutex_);
        if (count_ == 0)
            return false;
        for (size_t submitted = 0; submitted < count; ++submitted) {
            const void* list = lists[submitted];
            if (!list)
                continue;
            for (size_t tracked = 0; tracked < count_; ++tracked) {
                if (slots_[tracked] == list)
                    return true;
            }
        }
        return false;
    }

    size_t TrackedCount() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return count_;
    }

private:
    mutable std::mutex mutex_;
    const void* slots_[kCapacity] = {};
    size_t next_ = 0;
    size_t count_ = 0;
};

// Command lists created by a caller that is not an overlay module: the application's, the system's, CE's own.
//
// An overlay that hooks ExecuteCommandLists in front of CE's handler forwards every application submission with
// itself as the immediate caller while CE's entry patch stays intact: RTSS injected into a running game follows CE's
// entry jump and hooks the code behind it (20261203_000959). The lists are what still tells that forward apart from
// the overlay's own work. Direct-mapped and lock-free, so the creation path never allocates or waits: a collision only
// evicts, and that list falls back to the caller classification alone. Never cleared on a resize - the application
// keeps its lists across one, and an address an overlay reuses is forgotten when the overlay creates its list there.
class ApplicationCommandListCache {
public:
    static constexpr size_t kSlots = 4096;

    void Note(const void* list) {
        if (list)
            slots_[SlotOf(list)].store(list, std::memory_order_relaxed);
    }

    void Forget(const void* list) {
        if (!list)
            return;
        const void* expected = list;
        slots_[SlotOf(list)].compare_exchange_strong(expected, nullptr, std::memory_order_relaxed);
    }

    bool ContainsAny(const void* const* lists, size_t count) const {
        if (!lists)
            return false;
        for (size_t i = 0; i < count; ++i) {
            if (lists[i] && slots_[SlotOf(lists[i])].load(std::memory_order_relaxed) == lists[i])
                return true;
        }
        return false;
    }

private:
    static size_t SlotOf(const void* list) {
        const uint64_t key = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(list)) >> 4;
        return static_cast<size_t>((key * 0x9E3779B97F4A7C15ull) >> 52);  // the top 12 bits: kSlots == 1 << 12
    }

    std::atomic<const void*> slots_[kSlots]{};
};

// The swapchain and queue the presenting frame goes through, and the per-frame
// capture state the ExecuteCommandLists trigger accumulates.
class TrackingState {
public:
    // --- Active output -------------------------------------------------------
    // `swapChain` is stored by identity only: a reference held here would outlive
    // the application's own and change a runtime's swapchain reference counting.
    //
    // Returns true when the identity changed, i.e. when the caller must (re)register the
    // destruction witness before this chain may ever be AddRef'd. The frame state belongs to
    // the previous chain and starts clean on the new one.
    //
    // `presentThreadId` is the thread that called Present for this connection, recorded on every
    // note rather than only for an application source Present: the Present thread is what separates
    // the frame's present-time draw from a third-party overlay's own render thread, and a chain
    // recorded without it lets that worker thread through (see MatchesPresentingThread).
    bool NoteActiveSwapChain(const void* swapChain, const void* queue, uint32_t presentThreadId) {
        std::lock_guard<std::mutex> lock(mutex_);
        const bool identityChanged = swapChain != swapChain_;
        if (identityChanged) {
            swapChain_ = swapChain;
            watchRegistered_ = false;
            // The previous chain's registration is deliberately not unregistered here: replacing it
            // proves nothing about that address still being alive, and the QueryInterface it would
            // take may read freed memory. Its callback clears nothing (the identity no longer
            // matches), and it dies with the chain it belongs to.
            destructionCookie_ = 0;
            frame_.Reset();
            presentCaptureCommitted_ = false;
            previousPresentThread_ = 0;
        } else if (presentThreadId != presentThread_) {
            // A frame generation runtime presents one chain from two threads - the application's real frames
            // from its own, the generated ones from the runtime's presenter (XeFG) - so both stay recognized.
            previousPresentThread_ = presentThread_;
        }
        queue_ = queue;
        presentThread_ = presentThreadId;
        return identityChanged;
    }

    // The recorded chain now carries a destruction callback (dx12_pre_third_party_capture.cpp):
    // only then may a reference be taken from it, because only then is its destruction observed.
    // `cookie` is the registration's handle, kept so the callback can be removed again.
    void MarkActiveSwapChainWatched(const void* swapChain, uint32_t cookie) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (swapChain != swapChain_)
            return;
        watchRegistered_ = true;
        destructionCookie_ = cookie;
    }

    // Hands out the recorded registration once, and only for the chain it belongs to, so the caller
    // can unregister it outside this lock. Returns false when `swapChain` is not the recorded chain,
    // when no registration was made, or when it was already handed out: a cookie must never be
    // unregistered twice, and it must never be unregistered against another chain's notifier.
    //
    // The caller owns the liveness question: unregistering runs a QueryInterface against the chain,
    // so it is only ever safe where the swapchain is still alive (a resize, the hook's own shutdown).
    // A chain that reports its own destruction must not be touched again.
    bool TakeDestructionCookie(const void* swapChain, uint32_t* cookie) {
        if (!cookie)
            return false;
        std::lock_guard<std::mutex> lock(mutex_);
        if (!swapChain || swapChain != swapChain_ || !watchRegistered_)
            return false;
        *cookie = destructionCookie_;
        watchRegistered_ = false;
        destructionCookie_ = 0;
        return *cookie != 0;
    }

    // Whether `currentThreadId` is a thread this connection presents on: the last one, or the one before it
    // when the chain alternates between two (a frame generation runtime's presenter and the application).
    // Unknown on both sides fails closed: a submission whose Present thread was never recorded, or a caller
    // without a thread, is never the frame's present-time draw. A third-party overlay's own render thread must
    // not be able to fire a mid-frame back buffer transition on a non-PRESENT back buffer.
    bool MatchesPresentingThread(uint32_t currentThreadId) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return currentThreadId != 0 && ((presentThread_ != 0 && currentThreadId == presentThread_) ||
                                        (previousPresentThread_ != 0 && currentThreadId == previousPresentThread_));
    }

    uint32_t PresentThread() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return presentThread_;
    }

    // Clears when `swapChain` is null or is the one recorded; returns whether
    // anything was cleared. A destroyed chain reports this from its own destruction callback,
    // where the address is still the recorded one.
    bool ClearActiveSwapChain(const void* swapChain) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!swapChain_)
            return false;
        if (swapChain && swapChain != swapChain_)
            return false;
        swapChain_ = nullptr;
        queue_ = nullptr;
        watchRegistered_ = false;
        destructionCookie_ = 0;
        return true;
    }

    const void* ActiveSwapChain() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return swapChain_;
    }

    const void* ActiveQueue() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return queue_;
    }

    // Whether `queue` carries the recorded swapchain's submissions: exactly the queue ProcessFrame
    // saw presenting. Another queue - the application's original queue, the current game queue, or
    // an auxiliary one - proves nothing about which connection is presenting, so it never matches.
    // A submission for a frame the presenting connection is torn down for (no active swapchain)
    // never matches.
    bool IsActiveOutputQueue(const void* queue) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return IsActiveOutputQueueLocked(queue);
    }

    // The recorded swapchain for `queue`, with a reference taken while the state
    // still holds it: a resize or device reset on another thread cannot free it
    // between the match and the caller's use. nullptr when it does not match, and
    // nullptr when the chain was never witnessed - a chain destroyed without a
    // resize leaves its address behind, and AddRef'ing that address would be a
    // use-after-free.
    template <typename T>
    T* AcquireActiveSwapChainForQueue(const void* queue) const {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!watchRegistered_ || !IsActiveOutputQueueLocked(queue))
            return nullptr;
        auto* swapChain = static_cast<T*>(const_cast<void*>(swapChain_));
        swapChain->AddRef();
        return swapChain;
    }

    // --- Per-frame capture state --------------------------------------------
    ce::third_party_capture::FrameCaptureState FrameState() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return frame_;
    }

    // The Present site takes this frame's state and closes it: what an overlay submission recorded
    // for this Present is consumed exactly once, and the next Present starts from a clean state.
    ce::third_party_capture::FrameCaptureState ConsumeFrameState() {
        std::lock_guard<std::mutex> lock(mutex_);
        const ce::third_party_capture::FrameCaptureState consumed = frame_;
        frame_.Reset();
        presentCaptureCommitted_ = true;
        return consumed;
    }

    // The Present site has made this Present's capture decision (it consumed the frame state, or its
    // own capture ran): a third-party submission that arrives from here until the next Present must
    // not copy, filter or screenshot a frame this Present already handled.
    bool PresentCaptureCommitted() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return presentCaptureCommitted_;
    }

    void NoteThirdPartyOverlayObserved() {
        std::lock_guard<std::mutex> lock(mutex_);
        ce::third_party_capture::NoteThirdPartyOverlayObserved(frame_);
    }

    void NoteVideoCaptured() {
        std::lock_guard<std::mutex> lock(mutex_);
        ce::third_party_capture::NotePreThirdPartyVideoCaptured(frame_);
    }

    void NoteScreenshotCaptured(uint64_t requestId) {
        std::lock_guard<std::mutex> lock(mutex_);
        ce::third_party_capture::NotePreThirdPartyScreenshotCaptured(frame_, requestId);
    }

    void NotePostProcessApplied() {
        std::lock_guard<std::mutex> lock(mutex_);
        ce::third_party_capture::NotePreThirdPartyPostProcessApplied(frame_);
    }

    // The Present is over: the next one starts clean, and its overlays may mark again.
    void ResetFrameState() {
        std::lock_guard<std::mutex> lock(mutex_);
        frame_.Reset();
        presentCaptureCommitted_ = false;
    }

    // --- Command lists -------------------------------------------------------
    // An overlay module created `list`: an application list that lived at this address before is gone.
    void NoteOverlayCommandList(const void* list) {
        applicationLists_.Forget(list);
        overlayLists_.Note(list);
    }

    // A caller that is not an overlay module created `list`.
    bool NoteApplicationCommandList(const void* list) {
        applicationLists_.Note(list);
        return overlayLists_.Forget(list);
    }

    bool BatchHoldsApplicationCommandList(const void* const* lists, size_t count) const {
        return applicationLists_.ContainsAny(lists, count);
    }

    bool IsOverlayCommandListBatch(const void* const* lists, size_t count) const {
        return overlayLists_.ContainsAny(lists, count);
    }

    size_t TrackedOverlayCommandLists() const { return overlayLists_.TrackedCount(); }

    // A device reset/recreate, a resize or a shutdown drops every tracked list:
    // pointers from a previous device are no longer meaningful. The destruction cookie is dropped
    // with the record - this path cannot prove the chain is still alive, so it never unregisters
    // (see TakeDestructionCookie); the registration dies with the chain it belongs to.
    void ClearAll() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            swapChain_ = nullptr;
            queue_ = nullptr;
            presentThread_ = 0;
            previousPresentThread_ = 0;
            watchRegistered_ = false;
            destructionCookie_ = 0;
            presentCaptureCommitted_ = false;
            frame_.Reset();
        }
        overlayLists_.Clear();
    }

private:
    bool IsActiveOutputQueueLocked(const void* queue) const {
        return queue && swapChain_ && queue == queue_;
    }

    mutable std::mutex mutex_;
    const void* swapChain_ = nullptr;
    const void* queue_ = nullptr;
    // The Present thread recorded for this connection; 0 until the first note.
    uint32_t presentThread_ = 0;
    uint32_t previousPresentThread_ = 0;  // a second thread presenting the same chain
    // Set once the recorded chain's destruction is observed; no reference is taken without it.
    bool watchRegistered_ = false;
    // The registration's handle, kept only while it can still be unregistered (see
    // TakeDestructionCookie).
    uint32_t destructionCookie_ = 0;
    bool presentCaptureCommitted_ = false;
    ce::third_party_capture::FrameCaptureState frame_{};
    CommandListRegistry overlayLists_;
    ApplicationCommandListCache applicationLists_;  // not dropped by ClearAll (see the class)
};

// Everything the ExecuteCommandLists detour checks before doing any work. Pure so
// the gate order (cheapest, most dangerous first) stays pinned by tests.
struct SubmitInspectionInputs {
    bool demandNeeded = false;         // EvaluateDemand(...).AnyNeeded()
    bool shuttingDown = false;         // HookIsShuttingDown()
    bool deviceRemoved = false;        // g_DeviceRemoved
    bool insideOwnOverlayEcl = false;  // dx12_hook_s_insideCEOverlayECLDepth > 0
    bool insidePostSlOverlayEcl = false;
    // The frame generation runtime's own batch already captured the final output before
    // any overlay drew: no-callback FSR composition, an FFX frame the topmost route owns.
    // A route that captures the final output at CE's Present site instead - Streamline
    // and DLSS frame generation, a runtime-owned swapchain (FSR with a present callback,
    // XeFG) - is not this: there the overlay draws first, and the clean copy taken here
    // is held for that site's capture to adopt (DX12CaptureHandoff::kHoldForPresentSite).
    bool runtimeCapturedBeforeOverlays = false;
    // Present-site GPU safety holds: CE must keep backbuffer work off this swapchain
    // (pending focus-loss fence, occluded/minimized/device-lost hold), or the overlay
    // itself must not submit separate GPU work on it.
    bool gpuWorkHeldForFocusLoss = false;
    bool separateGpuWorkBlocked = false;
    // Injection order and Present window:
    //  * CE must be intercepted below the foreign chain, where every foreign overlay
    //    draws before CE's Present for that frame; above the chain (or inside CE's own
    //    swapchain wrapper) the Present site already captured before the overlay did.
    bool belowForeignPresentChain = false;
    bool inWrapperPresent = false;
    //  * The overlay's draw belongs to the frame the game already submitted, on the
    //    presenting thread. A worker-thread or pre-submission submission is not a
    //    presented back buffer. This fails closed: an unrecorded Present thread (0) never
    //    matches, so it can never fire a mid-frame transition on a non-PRESENT back buffer.
    bool gameFrameSubmitted = false;
    bool onPresentThread = false;
    //  * CE's Present site already made this Present's capture decision.
    bool presentCaptureCommitted = false;
    bool activeOutputMatchesQueue = false;
};

constexpr bool ShouldInspectSubmitForPreThirdPartyCapture(const SubmitInspectionInputs& in) {
    if (!in.demandNeeded)
        return false;
    if (in.shuttingDown || in.deviceRemoved)
        return false;
    if (in.insideOwnOverlayEcl || in.insidePostSlOverlayEcl)
        return false;
    if (in.runtimeCapturedBeforeOverlays || in.gpuWorkHeldForFocusLoss || in.separateGpuWorkBlocked)
        return false;
    // One injection order only, and only while this Present's decision is still open.
    if (!in.belowForeignPresentChain || in.inWrapperPresent || in.presentCaptureCommitted)
        return false;
    // Overlay draws that are not part of the presented frame never touch its capture.
    if (!in.gameFrameSubmitted || !in.onPresentThread)
        return false;
    return in.activeOutputMatchesQueue;
}

}  // namespace ce::dx12_pre_third_party_capture
