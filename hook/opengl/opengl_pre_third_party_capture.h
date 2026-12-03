#pragma once

#include "opengl_hook_internal.h"

#include "opengl_pre_third_party_capture_policy.h"

// Injection-side plumbing for third-party overlay capture exclusion on OpenGL.
// The ordering decisions live in opengl_pre_third_party_capture_policy.h; this
// header carries the demand cache, the per-frame markers, the interception
// points and the screenshot readback SwapBegin shares.
//
// This header pulls opengl_hook_internal.h in itself, so a consumer includes
// only this one and never both.

// The caller of a hooked GL entry point. The D3D9/D3D8 paths use the same
// immediate-return-address evidence; the classifier answers from it which module
// made the call.
#ifndef CE_CAPTURE_RETURN_ADDRESS
#if defined(_MSC_VER)
#define CE_CAPTURE_RETURN_ADDRESS() _ReturnAddress()
#elif defined(__GNUC__)
#define CE_CAPTURE_RETURN_ADDRESS() __builtin_extract_return_addr(__builtin_return_address(0))
#else
#define CE_CAPTURE_RETURN_ADDRESS() nullptr
#endif
#endif

typedef void(WINAPI* glViewportProc_t)(GLint x, GLint y, GLsizei width, GLsizei height);

typedef void(WINAPI* glPushAttribProc_t)(GLbitfield mask);

namespace ce::opengl_pre_third_party {

// Reads OverlayConfig once per frame; every interception point below reads the
// resulting atomics only.
void RefreshDemand(SharedMemoryLayout* sharedMemory, bool isRecording, uint64_t pendingScreenshotRequestId);

// The same refresh from a configuration the caller already read: the swap site
// needs the inclusion flags anyway, so a second seqlock read of the same
// presentation is pure overhead.
void RefreshDemand(SharedMemoryLayout* sharedMemory, const OverlayConfig& config, bool isRecording,
                   uint64_t pendingScreenshotRequestId);

// The interception fast path: one relaxed load while no exclusion is configured.
bool ExclusionConfigured();

// Inline-hooks opengl32!glViewport and opengl32!glPushAttrib, once, at the first
// swap after an exclusion became configured. Nothing is patched while both
// options are default. A failed install leaves the status-quo ordering in place,
// exactly as before this feature.
void ArmOverlayHooksIfNeeded();

// A swap entry point is in flight. Set before CE's own swap work and cleared
// after it, so an overlay drawing below the swap entry is never intercepted
// twice - CE's copy there already happened, before the swap was forwarded.
void BeginSwapCall();
// Clears the swap window. Called at the end of SwapEnd.
void EndSwapCall();
// Forgets the per-frame markers: a copy belongs to one frame only, so it can
// never suppress the capture of a later one. Also called when a context is reset.
void ResetFrameState();

// The per-frame decision at the swap site: what still has to run once a
// pre-overlay copy may have covered this frame.
tpc::PresentSitePlan PlanSwapSite(bool isRecording, bool screenshotRequested, uint64_t pendingScreenshotRequestId);

// The swap site's work for one frame: the video copy or screenshot the
// pre-overlay markers leave to it, CE's own overlay, and the ordering the
// status quo used. `drawOverlay` renders CE's overlay for this frame, and
// `config` is the configuration read the swap entry already paid for.
void RunSwapSiteWork(HDC hdc, SharedMemoryLayout* sharedMemory, const OverlayConfig& config, bool isRecording,
                     bool shouldDrawOverlay, void (*drawOverlay)(HDC));

// The `glReadPixels` readback SwapBegin uses. Shared so a pre-overlay screenshot
// is pixel-identical to an overlay-included one. `sourceFramebuffer` (with its
// size) replaces the back buffer: the held clean frame.
bool ReadScreenshotPixels(HDC hdc, SharedMemoryLayout* sharedMemory, uint64_t requestId,
                          GLuint sourceFramebuffer = 0, int sourceWidth = 0, int sourceHeight = 0);

// CE's own overlay on the clean frame held at an overlay's call (PlanHold;
// opengl_pre_third_party_held_overlay.cpp).
//
// Blits the back buffer into the current context's held framebuffer, restoring
// every binding it touches. False leaves the frame to the caller's own copy.
bool HoldCleanFrame(HDC hdc);
// What this frame's held frame is read into at the swap.
void NoteHeld(bool video, uint64_t screenshotRequestId);
// Drops this frame's held-frame markers; a held screenshot not yet read is
// completed as failed. Part of ResetFrameState.
void ResetHeldFrameMarkers();
// For the duration of CE's overlay pass at the swap: the held frame is a mirror
// target of it. A no-op when this frame holds nothing.
class CeOverlayMirrorScope {
public:
    CeOverlayMirrorScope();
    ~CeOverlayMirrorScope();
    CeOverlayMirrorScope(const CeOverlayMirrorScope&) = delete;
    CeOverlayMirrorScope& operator=(const CeOverlayMirrorScope&) = delete;

private:
    bool active_ = false;
};
// At the swap, after CE's overlay pass: reads the held frame into the recording
// (its cadence was decided where it was held) and/or the screenshot.
void ReadHeldFrame(HDC hdc, SharedMemoryLayout* sharedMemory, bool isRecording);
// `context` is going away (null: every context): its held framebuffer goes with it.
void ForgetHeldFrame(HGLRC context);

// One hook point that a co-resident overlay's draw arrives through.
// `callerAddress` is that overlay's return address, taken inside the detour
// itself - this function cannot see it.
void InterceptThirdPartyOverlayDraw(const void* callerAddress);

// Records the real entry point that glBindFramebuffer/glBindFramebufferEXT
// forwards to, as handed out by the wglGetProcAddress interception.
void PublishBindFramebufferOriginal(bool extended, void* original);

// The wglGetProcAddress interception's contribution: for a framebuffer-bind
// name, resolves and records the real entry point and returns the detour that
// replaces it; null for every other name, and null while no exclusion is
// configured, so the default configuration leaves wglGetProcAddress exactly as
// transparent as it was (the request is then answered as before).
void* InterceptBindFramebufferProc(const char* procName);

// glBindFramebuffer/glBindFramebufferEXT are extension entry points, so these are
// reached through the wglGetProcAddress interception, not as exports.
void WINAPI DetourGlViewport(GLint x, GLint y, GLsizei width, GLsizei height);
void WINAPI DetourGlPushAttrib(GLbitfield mask);
void WINAPI DetourGlBindFramebuffer(GLenum target, GLuint framebuffer);
void WINAPI DetourGlBindFramebufferExt(GLenum target, GLuint framebuffer);

}  // namespace ce::opengl_pre_third_party
