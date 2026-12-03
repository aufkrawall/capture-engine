#include "opengl_hook_internal.h"

#include "opengl_pre_third_party_capture.h"

#include <cstring>
#include <iterator>
#include <vector>

#include "common/logging/log_meter.h"

#include "hook/overlay/overlay_compat.h"

namespace ce::opengl_pre_third_party {

namespace {

// Default configuration: no exclusion, so every interception point below
// returns after one relaxed load and the status-quo ordering is untouched.
std::atomic<bool> g_anyExclusionConfigured{false};
std::atomic<bool> g_videoDemanded{false};
std::atomic<bool> g_screenshotDemanded{false};

// Per-thread for the same reason the D3D9 state is: two GL contexts may swap
// from different threads.
tpc::FrameCaptureState& MutableFrameState() {
    static thread_local tpc::FrameCaptureState state;
    return state;
}

// A swap entry point is in flight on this thread: SwapBegin sets it before CE's
// own work, SwapEnd clears it after the outermost swap returned.
thread_local bool g_insideSwapCall = false;

// CE's own pre-overlay copy re-enters the hooked GL entry points through the
// overlay adapter and the capture path; nothing below may trigger from there.
thread_local bool g_insidePreOverlayCopy = false;

glViewportProc_t g_originalViewport = nullptr;
glPushAttribProc_t g_originalPushAttrib = nullptr;
glBindFramebuffer_t g_originalBindFramebuffer = nullptr;
glBindFramebuffer_t g_originalBindFramebufferExt = nullptr;

tpc::CaptureExclusionDemand CurrentDemand() {
    tpc::CaptureExclusionDemand demand{};
    demand.videoNeedsPreThirdPartyCapture = g_videoDemanded.load(std::memory_order_relaxed);
    demand.screenshotNeedsPreThirdPartyCapture = g_screenshotDemanded.load(std::memory_order_relaxed);
    return demand;
}

// Whether the pre-overlay copy owns this frame's video capture.
//
// `OpenGLCapture::CaptureFrame` skips frames on its own terms: the encoder
// falling behind, the target cadence, a lock someone else holds. None of those
// is a reason to let the swap site copy later - the overlay draws right after
// this point, so a copy taken there publishes the overlay's pixels, which is
// exactly what the exclusion must not do. Once the transport is initialized for
// this context and DC the frame therefore belongs to this site, and
// `NotePreThirdPartyVideoCaptured` keeps the swap site out of it.
//
// Only an uninitialized transport or a missing DC answers "not handled": nothing
// could have been published, so the swap site still has to do the work.
bool VideoTransportReadyAt(HDC hdc) {
    if (!hdc)
        return false;
    OpenGLCapture& capture = MutableOpenGLCapture();
    if (!capture.initialized) {
        if (opengl_hook_g_LegacyContext)
            return false;
        capture.Init(hdc);
        if (!capture.initialized)
            return false;
    }
    return wglGetCurrentContext() == opengl_hook_g_CaptureContext && hdc == opengl_hook_g_CaptureHDC;
}

void TriggerPreOverlayCopy() {
    SharedMemoryLayout* shm = g_IPC ? g_IPC->GetSharedMem() : nullptr;
    const bool isRecording = g_IPC && g_IPC->IsRecording();
    const uint64_t requestId = GetPendingScreenshotRequestId(shm);
    // One configuration read serves the demand and the hold below.
    const OverlayConfig config = shm ? shm->ReadOverlayConfig() : OverlayConfig{};
    RefreshDemand(shm, config, isRecording, requestId);

    tpc::FrameCaptureState& state = MutableFrameState();
    const tpc::PreOverlayTriggerPlan plan = PlanInterruption(CurrentDemand(), state, requestId, true);
    if (!plan.AnyWork())
        return;

    const HDC hdc = wglGetCurrentDC();
    if (!hdc)
        return;

    g_insidePreOverlayCopy = true;
    // CE's own overlay is drawn at CE's swap, after this call: a consumer that
    // wants it holds the clean frame for that pass instead of copying it here.
    const bool videoReady = plan.triggerVideoCapture && VideoTransportReadyAt(hdc);
    HoldInputs holdInputs;
    holdInputs.videoDue = videoReady;
    holdInputs.screenshotDue = plan.triggerScreenshot;
    holdInputs.ceOverlayShown = shm && config.showOverlay;
    holdInputs.videoIncludesCeOverlay = config.captureIncludeOverlay;
    holdInputs.screenshotIncludesCeOverlay = config.screenshotIncludeOverlay;
    holdInputs.legacyContext = opengl_hook_g_LegacyContext;
    HoldPlan hold = PlanHold(holdInputs);
    // The cadence is decided once per frame: CaptureFrame asks it for a frame
    // copied here, and a held frame asks it now. A frame it skips is settled.
    bool cadenceSkipped = false;
    if (hold.video && ShouldSkipCaptureForTargetCadence(shm, "OpenGL")) {
        hold.video = false;
        cadenceSkipped = true;
    }
    const bool cadenceAsked = hold.video;
    if (hold.Any() && !HoldCleanFrame(hdc))
        hold = HoldPlan{};

    bool videoCopied = false;
    bool screenshotCopied = false;
    if (videoReady) {
        if (hold.video) {
            NoteHeld(true, 0);
        } else if (!cadenceSkipped) {
            OpenGLCapture::Source source;
            source.cadenceDecided = cadenceAsked;
            MutableOpenGLCapture().CaptureFrame(hdc, source);
        }
        videoCopied = true;
        tpc::NotePreThirdPartyVideoCaptured(state);
    }
    if (plan.triggerScreenshot) {
        if (hold.screenshot) {
            // Answered at the swap, from the held frame (or failed there).
            NoteHeld(false, requestId);
            screenshotCopied = true;
        } else {
            screenshotCopied = ReadScreenshotPixels(hdc, shm, requestId);
        }
        if (screenshotCopied) {
            tpc::NotePreThirdPartyScreenshotCaptured(state, requestId);
        } else {
            CompleteScreenshotRequest(shm, requestId, ScreenshotRequestStatus::Failed, ERROR_READ_FAULT);
        }
    }
    g_insidePreOverlayCopy = false;

    static ce::log_meter::ChangeGate gate;
    const auto verdict = gate.Observe(ce::log_meter::FieldKey(videoCopied, screenshotCopied, hold.video,
                                                              hold.screenshot, opengl_hook_g_LegacyContext));
    if (verdict) {
        HookLogImportant(
            "OpenGL: Third-party overlay drew before CE's swap; copied the clean frame first (video=%d screenshot=%d "
            "heldForCeOverlay=%d/%d legacy=%d hdc=%p)%s",
            videoCopied ? 1 : 0, screenshotCopied ? 1 : 0, hold.video ? 1 : 0, hold.screenshot ? 1 : 0,
            opengl_hook_g_LegacyContext ? 1 : 0, hdc, ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
    }
}

// The publisher `InstallPublishedBatch` calls once a trampoline is built.
struct TrampolinePublication {
    void* volatile* destination = nullptr;
    void* fallback = nullptr;
};

void PublishTrampoline(void* trampoline, void* context) {
    auto* publication = static_cast<TrampolinePublication*>(context);
    InterlockedExchangePointer(publication->destination, trampoline ? trampoline : publication->fallback);
}

// Static so the publisher context outlives the install call.
TrampolinePublication g_viewportPublication{reinterpret_cast<void* volatile*>(&g_originalViewport), nullptr};
TrampolinePublication g_pushAttribPublication{reinterpret_cast<void* volatile*>(&g_originalPushAttrib), nullptr};

}  // namespace

void RefreshDemand(SharedMemoryLayout* sharedMemory, bool isRecording, uint64_t pendingScreenshotRequestId) {
    RefreshDemand(sharedMemory, sharedMemory ? sharedMemory->ReadOverlayConfig() : OverlayConfig{}, isRecording,
                  pendingScreenshotRequestId);
}

void RefreshDemand(SharedMemoryLayout* sharedMemory, const OverlayConfig& config, bool isRecording,
                   uint64_t pendingScreenshotRequestId) {
    if (!sharedMemory) {
        g_anyExclusionConfigured.store(false, std::memory_order_relaxed);
        g_videoDemanded.store(false, std::memory_order_relaxed);
        g_screenshotDemanded.store(false, std::memory_order_relaxed);
        return;
    }
    const tpc::CaptureExclusionDemand demand =
        SelectDemand(isRecording, pendingScreenshotRequestId != 0, config.captureIncludeThirdPartyOverlays,
                     config.screenshotIncludeThirdPartyOverlays);
    g_videoDemanded.store(demand.videoNeedsPreThirdPartyCapture, std::memory_order_relaxed);
    g_screenshotDemanded.store(demand.screenshotNeedsPreThirdPartyCapture, std::memory_order_relaxed);
    g_anyExclusionConfigured.store(!config.captureIncludeThirdPartyOverlays ||
                                      !config.screenshotIncludeThirdPartyOverlays,
                                  std::memory_order_relaxed);
}

bool ExclusionConfigured() {
    return g_anyExclusionConfigured.load(std::memory_order_relaxed);
}

void BeginSwapCall() {
    g_insideSwapCall = true;
}

void EndSwapCall() {
    g_insideSwapCall = false;
    MutableFrameState().Reset();
    ResetHeldFrameMarkers();
}

void ResetFrameState() {
    MutableFrameState().Reset();
    ResetHeldFrameMarkers();
}

tpc::PresentSitePlan PlanSwapSite(bool isRecording, bool screenshotRequested, uint64_t pendingScreenshotRequestId) {
    return tpc::PlanPresentSite(isRecording, screenshotRequested, pendingScreenshotRequestId, MutableFrameState());
}

void RunSwapSiteWork(HDC hdc, SharedMemoryLayout* sharedMemory, const OverlayConfig& config, bool isRecording,
                     bool shouldDrawOverlay, void (*drawOverlay)(HDC)) {
    const uint64_t screenshotRequestId = GetPendingScreenshotRequestId(sharedMemory);
    const bool screenshotRequested = screenshotRequestId != 0;
    const bool captureIncludeOverlay = sharedMemory ? config.captureIncludeOverlay : true;
    const bool screenshotIncludeOverlay = sharedMemory ? config.screenshotIncludeOverlay : true;
    const bool screenshotAfterOverlay = screenshotRequested && shouldDrawOverlay && screenshotIncludeOverlay;
    const bool screenshotBeforeOverlay = screenshotRequested && !screenshotAfterOverlay;

    // An overlay that drew before this swap was already copied, clean, at its own
    // entry point. This site then must not publish the same frame again - with
    // the overlay in it (opengl_pre_third_party_capture_policy.h).
    RefreshDemand(sharedMemory, config, isRecording, screenshotRequested ? screenshotRequestId : 0);
    // Only now can the draw interception be needed: while both options are
    // default glViewport/glPushAttrib stay unhooked, so the interception costs
    // nothing at all rather than one relaxed load per call.
    ArmOverlayHooksIfNeeded();
    const tpc::PresentSitePlan presentSite = PlanSwapSite(isRecording, screenshotRequested, screenshotRequestId);
    const bool runScreenshot = ShouldRunSwapScreenshot(presentSite);

    auto doCapture = [hdc, isRecording]() {
        OpenGLCapture& capture = MutableOpenGLCapture();
        if (isRecording) {
            if (!capture.initialized && !opengl_hook_g_LegacyContext) {
                capture.Init(hdc);
                if (capture.initialized) {
                    opengl_hook_g_CaptureContext = wglGetCurrentContext();
                }
            }
            if (capture.initialized) {
                capture.CaptureFrame(hdc);
            }
        } else if (capture.initialized) {
            capture.Cleanup();
        }
    };

    auto doOverlay = [hdc, shouldDrawOverlay, drawOverlay]() {
        if (shouldDrawOverlay && drawOverlay) {
            drawOverlay(hdc);
        }
    };

    auto doScreenshot = [hdc, sharedMemory, screenshotRequestId]() {
        if (!sharedMemory)
            return;
        if (ReadScreenshotPixels(hdc, sharedMemory, screenshotRequestId))
            return;
        CompleteScreenshotRequest(sharedMemory, screenshotRequestId, ScreenshotRequestStatus::Failed,
                                  ERROR_READ_FAULT);
    };

    // The video consumer runs at most once per frame: the swap site keeps its
    // ordering, and a pre-overlay copy this frame suppresses it entirely.
    const bool videoRunsHere = isRecording && ShouldRunSwapCapture(presentSite, opengl_hook_g_LegacyContext);
    if (!isRecording) {
        // Releases the capture resources of a stopped recording, where the status
        // quo did it (before CE's overlay).
        doCapture();
    } else if (videoRunsHere && !captureIncludeOverlay) {
        doCapture();
    }
    if (runScreenshot && screenshotBeforeOverlay)
        doScreenshot();
    const int64_t overlayStartUs = PerfLogger::Get().IsEnabled() ? PerfLogger::GetQpcUs() : 0;
    {
        // A clean frame held at an overlay's call for CE's overlay receives the
        // same draws (PlanHold).
        const CeOverlayMirrorScope mirrorScope;
        doOverlay();
    }
    if (overlayStartUs != 0) {
        opengl_hook_g_LastOverlayUs = static_cast<int32_t>(PerfLogger::GetQpcUs() - overlayStartUs);
    }
    ReadHeldFrame(hdc, sharedMemory, isRecording);
    if (videoRunsHere && captureIncludeOverlay)
        doCapture();
    if (runScreenshot && screenshotAfterOverlay)
        doScreenshot();
}

bool ReadScreenshotPixels(HDC hdc, SharedMemoryLayout* sharedMemory, uint64_t requestId, GLuint sourceFramebuffer,
                          int sourceWidth, int sourceHeight) {
    if (!sharedMemory || !opengl_hook_pglReadPixels)
        return false;
    int width = sourceWidth;
    int height = sourceHeight;
    if (sourceFramebuffer == 0) {
        RECT rect = {};
        if (!GetClientRect(WindowFromDC(hdc), &rect))
            return false;
        width = rect.right - rect.left;
        height = rect.bottom - rect.top;
    }
    if (width <= 0 || height <= 0 || width > 16384 || height > 16384)
        return false;

    const size_t rowPitch = static_cast<size_t>(width) * 4;
    std::vector<uint8_t> pixels(rowPitch * static_cast<size_t>(height));

    // This readback runs in the middle of the application's frame when a
    // co-resident overlay draws (from inside the hooked glViewport,
    // glPushAttrib and glBindFramebuffer entries), so every piece of GL state it
    // touches is restored afterwards: the next draw of that overlay - and of the
    // application - must not inherit a different framebuffer, a pixel-pack buffer
    // or a pack layout.
    GLint previousReadFramebuffer = 0;
    GLint previousPixelPackBuffer = 0;
    GLint previousPackAlignment = 4;
    GLint previousPackRowLength = 0;
    GLint previousPackSkipRows = 0;
    GLint previousPackSkipPixels = 0;
    const bool packLayoutAvailable = opengl_hook_pglPixelStorei && opengl_hook_pglGetIntegerv;
    if (opengl_hook_pglGetIntegerv) {
        opengl_hook_pglGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &previousReadFramebuffer);
        if (opengl_hook_pglBindBuffer)
            opengl_hook_pglGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &previousPixelPackBuffer);
        if (packLayoutAvailable) {
            opengl_hook_pglGetIntegerv(GL_PACK_ALIGNMENT, &previousPackAlignment);
            opengl_hook_pglGetIntegerv(GL_PACK_ROW_LENGTH, &previousPackRowLength);
            opengl_hook_pglGetIntegerv(GL_PACK_SKIP_ROWS, &previousPackSkipRows);
            opengl_hook_pglGetIntegerv(GL_PACK_SKIP_PIXELS, &previousPackSkipPixels);
            // The buffer below is a densely packed BGRA image, so the pitch has
            // to be exactly `width * 4`: a wider row length, a skipped row or a
            // skipped pixel would read into the wrong pixels or past the end of
            // the buffer, and an alignment above 4 pads every odd width.
            opengl_hook_pglPixelStorei(GL_PACK_ALIGNMENT, 4);
            opengl_hook_pglPixelStorei(GL_PACK_ROW_LENGTH, 0);
            opengl_hook_pglPixelStorei(GL_PACK_SKIP_ROWS, 0);
            opengl_hook_pglPixelStorei(GL_PACK_SKIP_PIXELS, 0);
        }
    }
    // A pixel-pack buffer bound by the application would make glReadPixels treat
    // `pixels.data()` as an offset into that buffer, and the read framebuffer
    // binding decides what is read at all: the back buffer is what a swap would
    // publish, exactly as OpenGLCapture::CaptureFrame reads it.
    if (opengl_hook_pglBindBuffer)
        opengl_hook_pglBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    if (opengl_hook_pglBindFramebuffer)
        opengl_hook_pglBindFramebuffer(GL_READ_FRAMEBUFFER, sourceFramebuffer);

    // An error the application left pending is indistinguishable from this
    // read's own, so drain it first: otherwise a frame the application already
    // failed elsewhere would fail the screenshot with a spurious read fault. GL
    // holds one flag per error class, so a bounded drain clears them all.
    int drainedErrors = 0;
    while (opengl_hook_pglGetError && drainedErrors < 8 && opengl_hook_pglGetError() != 0 /* GL_NO_ERROR */)
        ++drainedErrors;

    opengl_hook_pglReadPixels(0, 0, width, height, GL_BGRA, GL_UNSIGNED_BYTE, pixels.data());
    const GLenum readError = opengl_hook_pglGetError ? opengl_hook_pglGetError() : 0;

    if (opengl_hook_pglBindFramebuffer)
        opengl_hook_pglBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(previousReadFramebuffer));
    if (opengl_hook_pglBindBuffer)
        opengl_hook_pglBindBuffer(GL_PIXEL_PACK_BUFFER, static_cast<GLuint>(previousPixelPackBuffer));
    if (packLayoutAvailable) {
        opengl_hook_pglPixelStorei(GL_PACK_ALIGNMENT, previousPackAlignment);
        opengl_hook_pglPixelStorei(GL_PACK_ROW_LENGTH, previousPackRowLength);
        opengl_hook_pglPixelStorei(GL_PACK_SKIP_ROWS, previousPackSkipRows);
        opengl_hook_pglPixelStorei(GL_PACK_SKIP_PIXELS, previousPackSkipPixels);
    }
    if (readError != 0 /* GL_NO_ERROR */)
        return false;

    // glReadPixels hands back bottom-up rows; the screenshot queue is top-down.
    std::vector<uint8_t> row(rowPitch);
    for (int y = 0; y < height / 2; ++y) {
        uint8_t* top = pixels.data() + static_cast<size_t>(y) * rowPitch;
        uint8_t* bottom = pixels.data() + static_cast<size_t>(height - 1 - y) * rowPitch;
        memcpy(row.data(), top, rowPitch);
        memcpy(top, bottom, rowPitch);
        memcpy(bottom, row.data(), rowPitch);
    }
    return QueueScreenshotPixels(sharedMemory, requestId, pixels.data(), static_cast<uint32_t>(width),
                                 static_cast<uint32_t>(height), static_cast<uint32_t>(rowPitch),
                                 ScreenshotPixelFormat::BGRA8, ScreenshotColorEncoding::SRGB);
}

void InterceptThirdPartyOverlayDraw(const void* callerAddress) {
    // Fast path first: the default configuration costs one relaxed load.
    if (!ExclusionConfigured())
        return;
    if (g_insidePreOverlayCopy)
        return;
    // Nobody asked for this frame: two relaxed loads, and the caller
    // classification - which walks module ranges - is never reached.
    if (!DemandActive(CurrentDemand()))
        return;
    if (!InterruptEligible(true, opengl_hook_g_InOverlayRender, opengl_hook_g_SwapRecurse, g_insideSwapCall,
                           callerAddress != nullptr))
        return;
    if (HookIsShuttingDown())
        return;
    if (!ce::overlay_compat::IsThirdPartyOverlayCallerForCaptureExclusion(callerAddress))
        return;
    TriggerPreOverlayCopy();
}

namespace {

// The draw interception is patched at most once per process.
std::atomic<bool> g_overlayHooksArmed{false};

void InstallOverlayDrawHooks(HMODULE glModule) {
    if (!glModule)
        return;
    void* viewportTarget = reinterpret_cast<void*>(GetProcAddress(glModule, "glViewport"));
    void* pushAttribTarget = reinterpret_cast<void*>(GetProcAddress(glModule, "glPushAttrib"));
    // Seed the fallbacks from the untouched exports before the entries are
    // patched, so a detour that goes live during the commit still forwards.
    g_viewportPublication.fallback = viewportTarget;
    g_pushAttribPublication.fallback = pushAttribTarget;

    InlineHook::PublishedHookSpec specs[] = {
        {viewportTarget, reinterpret_cast<void*>(&DetourGlViewport), nullptr, &PublishTrampoline,
         &g_viewportPublication, false, InlineHook::ForeignEntryPolicy::kPrepend, false},
        {pushAttribTarget, reinterpret_cast<void*>(&DetourGlPushAttrib), nullptr, &PublishTrampoline,
         &g_pushAttribPublication, false, InlineHook::ForeignEntryPolicy::kPrepend, false},
    };
    InlineHook::InstallPublishedBatch(specs, std::size(specs));

    // A failed install is the status-quo ordering, not a defect: the swap-site
    // copy still runs, it just cannot exclude an overlay that draws earlier.
    if (!specs[0].installed) {
        HookLogImportant("OpenGL: glViewport interception unavailable (%p); overlay draws below the swap stay included",
                         viewportTarget);
    }
    if (!specs[1].installed) {
        HookLogImportant("OpenGL: glPushAttrib interception unavailable (%p); overlay draws below the swap stay "
                         "included",
                         pushAttribTarget);
    }
    if (specs[0].installed || specs[1].installed) {
        HookLog("OpenGL: Overlay draw interception installed (glViewport=%d glPushAttrib=%d)",
                specs[0].installed ? 1 : 0, specs[1].installed ? 1 : 0);
    }
}

}  // namespace

void ArmOverlayHooksIfNeeded() {
    if (!ShouldArmOverlayHooks(ExclusionConfigured(), g_overlayHooksArmed.load(std::memory_order_relaxed)))
        return;
    if (g_overlayHooksArmed.exchange(true, std::memory_order_acq_rel))
        return;
    // The option can be turned on long after injection, so the exports are
    // patched at the first swap that sees it, on the thread already inside the
    // swap path. One attempt: a failed install keeps the status-quo ordering and
    // must not retry (and log) on every frame.
    InstallOverlayDrawHooks(GetModuleHandleA("opengl32.dll"));
}

void PublishBindFramebufferOriginal(bool extended, void* original) {
    if (!original)
        return;
    if (extended) {
        if (!g_originalBindFramebufferExt)
            g_originalBindFramebufferExt = reinterpret_cast<glBindFramebuffer_t>(original);
        return;
    }
    if (!g_originalBindFramebuffer)
        g_originalBindFramebuffer = reinterpret_cast<glBindFramebuffer_t>(original);
}

void* InterceptBindFramebufferProc(const char* procName) {
    if (!procName || !opengl_hook_oWglGetProcAddress)
        return nullptr;
    const bool plain = strcmp(procName, "glBindFramebuffer") == 0;
    const bool extended = strcmp(procName, "glBindFramebufferEXT") == 0;
    if (!plain && !extended)
        return nullptr;
    void* original = reinterpret_cast<void*>(opengl_hook_oWglGetProcAddress(procName));
    if (!original)
        return nullptr;
    // The entry point is recorded even while nothing intercepts it: the option
    // may be turned on long after the application resolved it once, and the
    // detour has to forward to the real one from that moment on.
    PublishBindFramebufferOriginal(extended, original);
    // Answering nothing leaves wglGetProcAddress completely transparent - the
    // caller resolves the driver's own entry point - for the default
    // configuration, which has no draw interception anywhere else either.
    if (!ExclusionConfigured())
        return nullptr;
    return extended ? reinterpret_cast<void*>(&DetourGlBindFramebufferExt)
                    : reinterpret_cast<void*>(&DetourGlBindFramebuffer);
}

void WINAPI DetourGlViewport(GLint x, GLint y, GLsizei width, GLsizei height) {
    InterceptThirdPartyOverlayDraw(CE_CAPTURE_RETURN_ADDRESS());
    if (g_originalViewport)
        g_originalViewport(x, y, width, height);
}

void WINAPI DetourGlPushAttrib(GLbitfield mask) {
    InterceptThirdPartyOverlayDraw(CE_CAPTURE_RETURN_ADDRESS());
    if (g_originalPushAttrib)
        g_originalPushAttrib(mask);
}

void WINAPI DetourGlBindFramebuffer(GLenum target, GLuint framebuffer) {
    InterceptThirdPartyOverlayDraw(CE_CAPTURE_RETURN_ADDRESS());
    if (g_originalBindFramebuffer)
        g_originalBindFramebuffer(target, framebuffer);
}

void WINAPI DetourGlBindFramebufferExt(GLenum target, GLuint framebuffer) {
    InterceptThirdPartyOverlayDraw(CE_CAPTURE_RETURN_ADDRESS());
    if (g_originalBindFramebufferExt)
        g_originalBindFramebufferExt(target, framebuffer);
}

}  // namespace ce::opengl_pre_third_party
