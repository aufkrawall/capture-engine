#pragma once

#include <atomic>
#include <cstdint>

#include "common/overlay/third_party_capture_policy.h"

#if !defined(CE_CAPTURE_RETURN_ADDRESS)
#if defined(__clang__) || defined(__GNUC__)
#define CE_CAPTURE_RETURN_ADDRESS() __builtin_extract_return_addr(__builtin_return_address(0))
#elif defined(_MSC_VER)
#define CE_CAPTURE_RETURN_ADDRESS() _ReturnAddress()
#else
#define CE_CAPTURE_RETURN_ADDRESS() nullptr
#endif
#endif

// Third-party injected overlays (RTSS, Steam, Discord, Rockstar, EOS, ...) draw
// into the same back buffer CE captures, so the Present-site capture always
// contains their pixels. While `captureIncludeThirdPartyOverlays` /
// `screenshotIncludeThirdPartyOverlays` ask for exclusion, the detours below
// snapshot the frame at the first submit a third-party overlay makes - before
// that overlay's GPU work is forwarded - and the Present site skips what was
// already taken. common/overlay/third_party_capture_policy.h owns both
// decisions; this module owns the D3D11/D3D10 state they run against.
//
// Both settings default to on: `g_AnyThirdPartyExclusionConfigured` then stays
// false, and every hot-path detour returns after one relaxed atomic load.

struct IDXGISwapChain;
struct ID3D10Device;
struct ID3D10RenderTargetView;
struct ID3D10Resource;
struct ID3D11DeviceContext;
struct ID3D11RenderTargetView;
struct ID3D11Resource;

namespace ce::dx11_pre_third_party {

// --- Present site ------------------------------------------------------------

// Refreshed once per Present: true while a video or screenshot exclusion is
// requested, i.e. while the hot path has anything to do at all. This is the
// hot path's only per-submit cost; the demand itself is read live at the
// trigger site, because a request that arrives after this Present must still be
// taken before an overlay draws.
extern std::atomic<bool> g_AnyThirdPartyExclusionConfigured;

// Adopts `swapChain` as the target a pre-overlay capture reads from and records
// the immediate context it presents on. A null `context` (CE's own overlay off,
// so nothing ever cached one) is resolved from the chain itself and kept, so a
// present that cannot name its context never disarms the hot path.
void NoteActiveSwapChain11(IDXGISwapChain* swapChain, ID3D11DeviceContext* context);
void NoteActiveSwapChain10(IDXGISwapChain* swapChain, ID3D10Device* device);

// Publishes whether this frame asks for exclusion: the hot path's gate.
void PublishExclusionGate(bool exclusionConfigured);

// Gives the context that draws for `swapChain` the pre-overlay detours even when
// forced AF never installed the context hooks (late injection, AF off). The only
// place the submit detours are installed: while both settings keep third-party
// overlays the user asked for nothing, so no submit pays a detour or a lookup for
// a feature that is off.
void EnsureCaptureOrderingHooks(IDXGISwapChain* swapChain);

// Drops the tracked target and the frame's pending results (resize, shutdown).
void ClearActiveSwapChain();

// What the pre-overlay detours recorded for the frame this Present ends. Safe to
// call from a worker thread: every access to the frame state is serialized.
ce::third_party_capture::FrameCaptureState FrameCaptureSnapshot();
void ResetFrameCaptureState();

// Resets the per-frame state however the Present site returns: what a
// third-party overlay did this frame must not leak into the next one.
class FrameResetScope {
public:
    FrameResetScope() = default;
    FrameResetScope(const FrameResetScope&) = delete;
    FrameResetScope& operator=(const FrameResetScope&) = delete;
    ~FrameResetScope() { ResetFrameCaptureState(); }
};

// Installs the D3D10 device detours; the D3D10 counterpart of the context hooks.
// Only called while an exclusion is configured, and answers whether `device` now
// submits through them: the Present site marks the chain only on true, so a
// device the detours never reached retries instead of paying for nothing.
bool InstallD3D10CaptureOrderingHooks(ID3D10Device* device);

// --- Hot path ---------------------------------------------------------------

// What an overlay's submit is about to write. Described without touching COM:
// the module resolves the chain's buffer 0 itself, and only once it knows the
// caller is an overlay, so a game's submits never pay for the comparison.
enum class OverlaySubmitKind {
    kBoundRenderTargets,  // a draw: whatever render target is bound right now
    kRenderTargets,       // an OM*SetRenderTargets: the views about to be bound
    kCopyDestination,     // a copy: its destination resource
    kCommandList,         // a deferred list: it binds its own targets, so an
                          // unbound context proves nothing
};

template <typename ResourceT, typename ViewT>
struct OverlaySubmit {
    OverlaySubmitKind kind = OverlaySubmitKind::kBoundRenderTargets;
    ViewT* const* renderTargetViews = nullptr;
    unsigned numRenderTargetViews = 0;
    ResourceT* dstResource = nullptr;
};

using OverlaySubmit11 = OverlaySubmit<ID3D11Resource, ID3D11RenderTargetView>;
using OverlaySubmit10 = OverlaySubmit<ID3D10Resource, ID3D10RenderTargetView>;

// Reached from every submit a third-party overlay makes, before it is forwarded.
// A submit that does not render into the chain's back buffer is an offscreen UI
// pass and never ends the frame's snapshot budget.
void MaybeCaptureBeforeThirdPartyOverlay11(ID3D11DeviceContext* context, const void* returnAddress,
                                           const OverlaySubmit11& submit = {});
void MaybeCaptureBeforeThirdPartyOverlay10(ID3D10Device* device, const void* returnAddress,
                                           const OverlaySubmit10& submit = {});

// Everything the hot path must rule out besides the caller's identity. CE's own
// capture work would recurse into the snapshot it is part of, CE's overlay is
// not a third party's, and a deferred context has no presented frame to read.
struct HotPathBypass {
    bool ownCaptureInProgress = false;
    bool insideOwnOverlayRender = false;
    bool wrapperContextForwarding = false;
    bool shuttingDown = false;
    bool callerIsActiveImmediateContext = false;
    // CE's Present site already runs before a foreign overlay chain draws (or
    // inside the wrapper's Present), so the overlay's submits come after it and
    // its own capture already holds the frame without them. Snapshotting here as
    // well would capture twice and suppress the next frame.
    bool presentAlreadyAheadOfOverlay = false;
};

constexpr bool MaySnapshotBeforeOverlay(const HotPathBypass& bypass) {
    return !bypass.ownCaptureInProgress && !bypass.insideOwnOverlayRender && !bypass.wrapperContextForwarding &&
           !bypass.shuttingDown && bypass.callerIsActiveImmediateContext && !bypass.presentAlreadyAheadOfOverlay;
}

}  // namespace ce::dx11_pre_third_party
