#pragma once

namespace ce::dx12_overlay_policy {

// Whether an ExecuteCommandLists whose immediate caller is a third-party overlay is the overlay's own submission.
//
// With CE at this queue's live method entry, application dispatch reaches CE before any overlay below it, so an
// overlay caller is submitting its own work. If another entry sits above CE, that overlay can be forwarding the
// application's call: count it. Inspect this invocation's queue, never earlier calls or module generations. An
// already-loaded overlay can install a hook later, and two queues need not have the same chain.
//
// CE holds the live entry in two forms. A vtable hook puts `ceEntry` (CE's detour) in the slot. An inline hook on
// D3D12Core's native method leaves the slot untouched and patches the method's first bytes instead: the slot then
// holds `ceInlineOwnedEntry`, the native method whose entry patch is still CE's (nullptr when CE did not inline-hook
// it or another component re-patched it above CE). Comparing the slot only against the detour made every overlay
// submission "unproven" once the inline hook shipped, which silently disabled third-party capture exclusion
// (Strange Brigade DX12 + RTSS, 2026-12-01).
//
// CE at the entry does not put CE first: an overlay can hook the code CE's entry jump leads to. RTSS injected into a
// running game does (20261203_000959) - it follows the jump and hooks behind it, so every application submission
// reached CE with RTSS as the immediate caller. Counting none of them, CE saw no game frame and stopped drawing its
// overlay. `batchHoldsApplicationList` - a submitted list that a non-overlay caller created - is that forward.
inline bool IsOverlayOwnedEclSubmission(bool immediateCallerIsOverlay, const void* currentQueueEntry,
                                        const void* ceEntry, const void* ceInlineOwnedEntry,
                                        bool batchHoldsApplicationList) {
    if (!immediateCallerIsOverlay || !currentQueueEntry || batchHoldsApplicationList)
        return false;
    return (ceEntry && currentQueueEntry == ceEntry) || (ceInlineOwnedEntry && currentQueueEntry == ceInlineOwnedEntry);
}

}  // namespace ce::dx12_overlay_policy
