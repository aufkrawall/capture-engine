#include "opengl_hook_internal.h"

#include "opengl_pre_third_party_capture.h"

#include <atomic>
#include <mutex>

#include "common/logging/log_meter.h"

// CE's own overlay on the clean frame held at a third-party overlay's call (PlanHold): the held framebuffer, the
// mirror scope around CE's overlay pass at the swap, and the swap's read of the held frame after that pass.

#ifndef GL_PIXEL_UNPACK_BUFFER
#define GL_PIXEL_UNPACK_BUFFER 0x88EC
#endif
#ifndef GL_PIXEL_UNPACK_BUFFER_BINDING
#define GL_PIXEL_UNPACK_BUFFER_BINDING 0x88EF
#endif
#ifndef GL_SCISSOR_TEST
#define GL_SCISSOR_TEST 0x0C11
#endif

namespace ce::opengl_pre_third_party {

namespace {

// The clean frame of one context: a texture of the window's client size behind a framebuffer object. GL objects
// belong to the context that created them, so the frame is used only while that context is current.
struct HeldFrame {
    HGLRC context = nullptr;
    GLuint texture = 0;
    GLuint framebuffer = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    // A framebuffer the driver called incomplete is not built again for this context.
    bool failed = false;
};

std::mutex g_heldMutex;
HeldFrame g_held;

// What this frame's held frame is for, and whether CE's overlay pass drew onto it. The overlay's call, CE's overlay
// and the swap run on the presenting thread in that order. Keyed by that thread's id (under g_heldMutex) rather than
// kept in thread_local storage, whose per-thread template has a hard budget (tools/verify_pe_hardening.py);
// `g_markedThread` is the lock-free fast path every swap reads. A thread id is never 0.
struct HeldMarkers {
    DWORD thread = 0;
    bool video = false;
    uint64_t screenshotRequestId = 0;
    bool mirrored = false;
};
HeldMarkers g_markers;
std::atomic<DWORD> g_markedThread{0};

bool MarkedOnThisThread() {
    return g_markedThread.load(std::memory_order_relaxed) == GetCurrentThreadId();
}

// Requires g_heldMutex. This thread's markers, cleared.
HeldMarkers TakeMarkersLocked() {
    if (g_markers.thread != GetCurrentThreadId())
        return HeldMarkers{};
    const HeldMarkers taken = g_markers;
    g_markers = HeldMarkers{};
    g_markedThread.store(0, std::memory_order_relaxed);
    return taken;
}

typedef GLboolean(WINAPI* glIsEnabledProc_t)(GLenum cap);
typedef void(WINAPI* glDisableProc_t)(GLenum cap);

struct ScissorApi {
    glIsEnabledProc_t isEnabled = nullptr;
    glDisableProc_t disable = nullptr;
};

const ScissorApi& Scissor() {
    static const ScissorApi api = [] {
        ScissorApi resolved;
        const HMODULE gl = GetModuleHandleA("opengl32.dll");
        if (gl) {
            resolved.isEnabled = reinterpret_cast<glIsEnabledProc_t>(GetProcAddress(gl, "glIsEnabled"));
            resolved.disable = reinterpret_cast<glDisableProc_t>(GetProcAddress(gl, "glDisable"));
        }
        return resolved;
    }();
    return api;
}

bool FramebufferApiAvailable() {
    return opengl_hook_pglGenFramebuffers && opengl_hook_pglDeleteFramebuffers && opengl_hook_pglBindFramebuffer &&
           opengl_hook_pglFramebufferTexture2D && opengl_hook_pglCheckFramebufferStatus &&
           opengl_hook_pglGenTextures && opengl_hook_pglDeleteTextures && opengl_hook_pglBindTexture &&
           opengl_hook_pglTexImage2D && opengl_hook_pglBlitFramebuffer && opengl_hook_pglGetIntegerv &&
           opengl_hook_pglBindBuffer;
}

// Requires the held frame's context to be current.
void DeleteHeldObjects(HeldFrame& held) {
    if (held.framebuffer && opengl_hook_pglDeleteFramebuffers)
        opengl_hook_pglDeleteFramebuffers(1, &held.framebuffer);
    if (held.texture && opengl_hook_pglDeleteTextures)
        opengl_hook_pglDeleteTextures(1, &held.texture);
    held.framebuffer = 0;
    held.texture = 0;
    held.width = 0;
    held.height = 0;
}

// Builds the framebuffer of `width` x `height` in the current context; the caller restores the bindings.
bool CreateHeldObjects(HeldFrame& held, uint32_t width, uint32_t height) {
    GLint unpackBuffer = 0;
    opengl_hook_pglGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &unpackBuffer);
    // With an unpack buffer bound, the null pointer below would be an offset into it.
    if (unpackBuffer)
        opengl_hook_pglBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    opengl_hook_pglGenTextures(1, &held.texture);
    opengl_hook_pglBindTexture(GL_TEXTURE_2D, held.texture);
    opengl_hook_pglTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(width), static_cast<GLsizei>(height),
                              0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    if (unpackBuffer)
        opengl_hook_pglBindBuffer(GL_PIXEL_UNPACK_BUFFER, static_cast<GLuint>(unpackBuffer));
    opengl_hook_pglGenFramebuffers(1, &held.framebuffer);
    opengl_hook_pglBindFramebuffer(GL_DRAW_FRAMEBUFFER, held.framebuffer);
    opengl_hook_pglFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, held.texture, 0);
    const GLenum status = opengl_hook_pglCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        HookLogImportant("OpenGL: Held clean frame for CE's overlay unavailable: framebuffer status 0x%X (%ux%u); "
                         "recording the clean frame without CE's overlay for this context",
                         static_cast<unsigned>(status), width, height);
        DeleteHeldObjects(held);
        held.failed = true;
        return false;
    }
    held.width = width;
    held.height = height;
    return true;
}

}  // namespace

bool HoldCleanFrame(HDC hdc) {
    if (!hdc || !FramebufferApiAvailable() || HookIsShuttingDown())
        return false;
    const HGLRC context = wglGetCurrentContext();
    RECT rect = {};
    if (!context || !GetClientRect(WindowFromDC(hdc), &rect))
        return false;
    const uint32_t width = static_cast<uint32_t>(std::max<LONG>(0, rect.right - rect.left));
    const uint32_t height = static_cast<uint32_t>(std::max<LONG>(0, rect.bottom - rect.top));
    if (width == 0 || height == 0 || width > 16384 || height > 16384)
        return false;

    std::lock_guard<std::mutex> lock(g_heldMutex);
    // Another context's objects cannot be deleted from here; they go with that context.
    if (g_held.context != context) {
        g_held = HeldFrame{};
        g_held.context = context;
    }
    if (g_held.failed)
        return false;

    // Mid-frame, inside the overlay's own call: every binding touched below is the application's.
    GLint previousRead = 0;
    GLint previousDraw = 0;
    GLint previousTexture = 0;
    opengl_hook_pglGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previousRead);
    opengl_hook_pglGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &previousDraw);
    opengl_hook_pglGetIntegerv(GL_TEXTURE_BINDING_2D, &previousTexture);

    if (g_held.framebuffer && (g_held.width != width || g_held.height != height))
        DeleteHeldObjects(g_held);
    bool ready = g_held.framebuffer != 0;
    const bool created = !ready;
    if (!ready)
        ready = CreateHeldObjects(g_held, width, height);
    if (ready) {
        // The blit honours the scissor test, which the application may have left on.
        const ScissorApi& scissor = Scissor();
        const bool scissorWasEnabled = scissor.isEnabled && scissor.isEnabled(GL_SCISSOR_TEST);
        if (scissorWasEnabled && scissor.disable)
            scissor.disable(GL_SCISSOR_TEST);
        opengl_hook_pglBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        opengl_hook_pglBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_held.framebuffer);
        opengl_hook_pglBlitFramebuffer(0, 0, static_cast<GLint>(width), static_cast<GLint>(height), 0, 0,
                                       static_cast<GLint>(width), static_cast<GLint>(height),
                                       0x4000 /*GL_COLOR_BUFFER_BIT*/, 0x2600 /*GL_NEAREST*/);
        if (scissorWasEnabled && opengl_hook_pglEnable)
            opengl_hook_pglEnable(GL_SCISSOR_TEST);
    }
    opengl_hook_pglBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(previousTexture));
    opengl_hook_pglBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(previousRead));
    opengl_hook_pglBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(previousDraw));

    static ce::log_meter::ChangeGate gate;
    const auto verdict = gate.Observe(ce::log_meter::FieldKey(ready, width, height));
    if (verdict) {
        HookLogImportant("OpenGL: Clean frame %s for CE's overlay (%ux%u ctx=%p created=%d)%s",
                         ready ? "held" : "not held", width, height, context, created ? 1 : 0,
                         ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
    }
    return ready;
}

void NoteHeld(bool video, uint64_t screenshotRequestId) {
    const DWORD self = GetCurrentThreadId();
    std::lock_guard<std::mutex> lock(g_heldMutex);
    // Another thread's markers belong to a frame of its own; the held framebuffer is the current context's anyway.
    if (g_markers.thread != self)
        g_markers = HeldMarkers{self, false, 0, false};
    g_markers.video = g_markers.video || video;
    if (screenshotRequestId != 0)
        g_markers.screenshotRequestId = screenshotRequestId;
    g_markedThread.store(self, std::memory_order_relaxed);
}

void ResetHeldFrameMarkers() {
    if (!MarkedOnThisThread())
        return;
    HeldMarkers dropped;
    {
        std::lock_guard<std::mutex> lock(g_heldMutex);
        dropped = TakeMarkersLocked();
    }
    // A held screenshot whose swap never came is answered, not left waiting.
    if (dropped.screenshotRequestId != 0) {
        SharedMemoryLayout* sharedMemory = g_IPC ? g_IPC->GetSharedMem() : nullptr;
        if (sharedMemory)
            CompleteScreenshotRequest(sharedMemory, dropped.screenshotRequestId, ScreenshotRequestStatus::Failed,
                                      ERROR_READ_FAULT);
        HookLogImportant("OpenGL: Held screenshot request %llu dropped: the frame ended before its swap",
                         static_cast<unsigned long long>(dropped.screenshotRequestId));
    }
}

CeOverlayMirrorScope::CeOverlayMirrorScope() {
    if (!MarkedOnThisThread())
        return;
    GLuint framebuffer = 0;
    {
        std::lock_guard<std::mutex> lock(g_heldMutex);
        if (g_markers.thread == GetCurrentThreadId() && g_held.context == wglGetCurrentContext())
            framebuffer = g_held.framebuffer;
    }
    if (!framebuffer)
        return;
    CustomOverlay::MirrorTargets targets;
    targets.AddHandle(framebuffer);
    g_OverlayAdapter.SetMirrorRenderTargets(targets);
    active_ = true;
}

CeOverlayMirrorScope::~CeOverlayMirrorScope() {
    if (!active_)
        return;
    g_OverlayAdapter.SetMirrorRenderTargets({});
    std::lock_guard<std::mutex> lock(g_heldMutex);
    if (g_markers.thread == GetCurrentThreadId())
        g_markers.mirrored = true;
}

void ReadHeldFrame(HDC hdc, SharedMemoryLayout* sharedMemory, bool isRecording) {
    if (!MarkedOnThisThread())
        return;
    OpenGLCapture::Source source;
    source.cadenceDecided = true;
    HeldMarkers markers;
    {
        std::lock_guard<std::mutex> lock(g_heldMutex);
        markers = TakeMarkersLocked();
        if (g_held.context == wglGetCurrentContext()) {
            source.framebuffer = g_held.framebuffer;
            source.width = g_held.width;
            source.height = g_held.height;
        }
    }
    const bool video = markers.video;
    const uint64_t screenshotRequestId = markers.screenshotRequestId;
    const bool mirrored = markers.mirrored;
    if (!video && screenshotRequestId == 0)
        return;
    bool videoRead = false;
    if (video && isRecording && source.framebuffer) {
        OpenGLCapture& capture = MutableOpenGLCapture();
        if (capture.initialized) {
            capture.CaptureFrame(hdc, source);
            videoRead = true;
        }
    }
    bool screenshotRead = false;
    if (screenshotRequestId != 0 && sharedMemory) {
        screenshotRead = source.framebuffer &&
                         ReadScreenshotPixels(hdc, sharedMemory, screenshotRequestId, source.framebuffer,
                                              static_cast<int>(source.width), static_cast<int>(source.height));
        if (!screenshotRead)
            CompleteScreenshotRequest(sharedMemory, screenshotRequestId, ScreenshotRequestStatus::Failed,
                                      ERROR_READ_FAULT);
    }

    static ce::log_meter::ChangeGate gate;
    const auto verdict = gate.Observe(
        ce::log_meter::FieldKey(mirrored, video, screenshotRequestId != 0, videoRead, screenshotRead));
    if (verdict) {
        HookLogImportant("OpenGL: Held clean frame read %s (video=%d/%d screenshot=%d/%d)%s",
                         mirrored ? "with CE's overlay drawn onto it"
                                  : "without CE's overlay (switched off, or its pass did not draw this frame)",
                         video ? 1 : 0, videoRead ? 1 : 0, screenshotRequestId != 0 ? 1 : 0, screenshotRead ? 1 : 0,
                         ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
    }
}

void ForgetHeldFrame(HGLRC context) {
    std::lock_guard<std::mutex> lock(g_heldMutex);
    if (!g_held.context || (context && g_held.context != context))
        return;
    if (wglGetCurrentContext() == g_held.context)
        DeleteHeldObjects(g_held);
    g_held = HeldFrame{};
}

}  // namespace ce::opengl_pre_third_party
