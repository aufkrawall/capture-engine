#pragma once

#include <windows.h>

#include <cstdint>

#include "dx8_pre_third_party_capture_policy.h"

// Injection-side plumbing for third-party overlay capture exclusion on D3D8.
// The ordering decision lives in dx8_pre_third_party_capture_policy.h; this
// header carries the demand cache and the calls the D3D8 detours make.

struct IDirect3DDevice8;
struct SharedMemoryLayout;

typedef HRESULT(STDMETHODCALLTYPE* D3D8BeginScene_t)(IDirect3DDevice8*);

// Armed at Present, only while an exclusion is configured.
inline D3D8BeginScene_t dx8_hook_oD3D8BeginScene = nullptr;

// Hook: IDirect3DDevice8::BeginScene (vtable[34]).
HRESULT STDMETHODCALLTYPE DetourD3D8BeginScene(IDirect3DDevice8* device);

namespace ce::dx8_pre_third_party {

// Reads OverlayConfig once per presentation; the intercept points below read the
// resulting atomics only.
void RefreshDemand(SharedMemoryLayout* sharedMemory, bool isRecording);

bool CaptureExcludesThirdPartyOverlays();

// Whether a clean copy already happened before an overlay drew into this frame.
// Read it before the FrameGuard below drops the marker, or the presentation site
// sees "nothing copied" and publishes the frame a second time.
bool VideoCapturedBeforeOverlay();
// Whether that copy is held for CE's overlay pass instead of published
// (HoldForCeOverlayAtBeginScene): the Present reads it after CE's overlay.
bool VideoHeldForCeOverlay();
// The Present read the held copy: logs, on change, whether CE's overlay is in it.
void NoteHeldCopyRead();

// For the duration of one DrawDX8Overlay: the held clean copy is a mirror target
// of CE's overlay pass. A no-op when this frame holds nothing.
class CeOverlayMirrorScope {
public:
    CeOverlayMirrorScope();
    ~CeOverlayMirrorScope();
    CeOverlayMirrorScope(const CeOverlayMirrorScope&) = delete;
    CeOverlayMirrorScope& operator=(const CeOverlayMirrorScope&) = delete;

private:
    bool active_ = false;
};

// Frame accounting: a pre-overlay BeginScene records that the copy already
// happened, and the presentation that consumes the marker drops it when it ends.
void EndFrame();

// Drops the frame accounting of the presentation in flight, on every return path.
// The marker has to be read before this scope ends (VideoCapturedBeforeOverlay).
struct FrameGuard {
    FrameGuard() = default;
    ~FrameGuard() { EndFrame(); }
    FrameGuard(const FrameGuard&) = delete;
    FrameGuard& operator=(const FrameGuard&) = delete;
};

// Marks the forwarded Present as in flight: a BeginScene an overlay below CE
// runs from inside it draws after this presentation's copy, so it must not start
// another one (see dx8_pre_third_party_capture_policy.h BeginSceneMayCopy).
struct ForwardedPresentGuard {
    ForwardedPresentGuard();
    ~ForwardedPresentGuard();
    ForwardedPresentGuard(const ForwardedPresentGuard&) = delete;
    ForwardedPresentGuard& operator=(const ForwardedPresentGuard&) = delete;
};

// Arms the BeginScene detour once an exclusion is configured. A no-op while the
// option is default.
void ArmBeginSceneHook(IDirect3DDevice8* device);

// Topology A: an overlay above CE began its own scene. `callerAddress` is the
// overlay's return address, taken inside the detour: this function cannot see it.
// A no-op while the forwarded Present is in flight (ForwardedPresentGuard).
void HandleBeginScene(IDirect3DDevice8* device, const void* callerAddress);

}  // namespace ce::dx8_pre_third_party
