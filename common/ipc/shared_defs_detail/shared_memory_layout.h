#pragma once

#include <intrin.h>  // for _mm_pause
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>  // for memcpy in seqlock helpers
#include <type_traits>

#include "common/platform/build_identity.h"

#ifndef MAX_PATH
#define MAX_PATH 260
#endif

#include "dlss_fg_publication.h"
#include "encoder_textures.h"
#include "frame_ring.h"
#include "presented_color_reports.h"
#include "session_source.h"
#include "shared_system_metrics.h"

// SharedMemoryLayout: the top-level mapped region every process agrees on.

#pragma pack(push, 8)

struct SharedMemoryLayout {
    // ============================================================================
    // Header - MUST be first for version validation before accessing other fields
    // NOTE: Layout changes require a version/name bump. Runtime consumers
    // validate the complete compiled ABI before dereferencing the payload.
    // ============================================================================
    std::atomic<uint32_t> magic{0};                        // Offset 0: Published last after initialization
    std::atomic<uint32_t> version{SHARED_MEMORY_VERSION};  // Offset 4: Layout version
    std::atomic<uint32_t> structSize{0};                   // Offset 8: sizeof(SharedMemoryLayout) for ABI check
    std::atomic<uint32_t> abiSignature{0};                 // Offset 12: Compiled layout fingerprint

    // Atomic access helpers for header fields
    uint32_t GetMagic() const {
        return magic.load(std::memory_order_acquire);
    }
    void SetMagic(uint32_t val) {
        magic.store(val, std::memory_order_release);
    }
    uint32_t GetVersion() const {
        return version.load(std::memory_order_acquire);
    }
    void SetVersion(uint32_t val) {
        version.store(val, std::memory_order_release);
    }

    // Host -> Hook (Host writes, Hook reads - use atomic accessors)
    OverlayConfig overlayConfig;
    // Seqlock for overlayConfig: odd = write in progress, even = stable.
    // Writers call BeginWriteOverlayConfig/EndWriteOverlayConfig.
    // Readers call ReadOverlayConfig() which retries until consistent.
    std::atomic<uint32_t> overlayConfigSeq{0};
    SharedGraphicsConfig graphicsConfig;  // Added graphics overrides

private:
    // Atomic backing fields for thread-safe cross-process access
    std::atomic<uint32_t> hostPID_{0};
    std::atomic<uint32_t> requestExit_{0};
    std::atomic<uint32_t> debugLogging_{0};
    std::atomic<uint32_t> logLevel_{0};
    std::atomic<int32_t> gpuPriority_{0};
    std::atomic<int32_t> copyQueuePriority_{0};
    std::atomic<int32_t> fenceWaitMode_{0};
    std::atomic<uint32_t> useGameQueue_{0};

public:
    char logFilePath[260];  // Path to log file (captureengine.log) - set once at
                            // init

    // Seqlock helpers for overlayConfig.
    // Host writer: BeginWriteOverlayConfig() ... write fields ... EndWriteOverlayConfig()
    // Hook reader: use ReadOverlayConfig() which retries until consistent.
    void BeginWriteOverlayConfig() {
        // Enter write section by transitioning sequence to odd.
        // Use CAS loop to avoid the wrap-around race window where two fetch_add
        // calls leave the sequence momentarily even while the writer is still active.
        uint32_t seq = overlayConfigSeq.load(std::memory_order_relaxed);
        uint32_t desired;
        do {
            desired = seq + 1;
            if ((desired & 1u) == 0u) {
                desired++;  // Skip even values to stay locked (odd)
            }
        } while (!overlayConfigSeq.compare_exchange_weak(seq, desired, std::memory_order_acq_rel,
                                                         std::memory_order_relaxed));
    }
    void EndWriteOverlayConfig() {
        // Publish writer completion by transitioning sequence back to even.
        overlayConfigSeq.fetch_add(1, std::memory_order_release);
    }
    OverlayConfig ReadOverlayConfig() const {
        OverlayConfig result{};
        uint32_t seq1 = 0;
        uint32_t seq2 = 0;
        // Spin limit guards against livelock if a writer stalls/crashes while
        // holding the odd sequence. After the limit, return whatever was last read.
        int spinCount = 0;
        do {
            seq1 = overlayConfigSeq.load(std::memory_order_acquire);
            if (seq1 & 1u) {
                // Writer active — spin briefly then retry
                _mm_pause();
                if (++spinCount > 10000)
                    return result;  // Return empty config; caller should retry later
                continue;
            }
            spinCount = 0;  // Reset on a clean even-seq read
            memcpy(&result, &overlayConfig, sizeof(OverlayConfig));
            seq2 = overlayConfigSeq.load(std::memory_order_acquire);
            if (seq1 != seq2) {
                _mm_pause();
            }
        } while (seq1 != seq2 || (seq2 & 1u));
        return result;
    }

    // Atomic accessors for Host -> Hook fields
    uint32_t GetHostPID() const {
        return hostPID_.load(std::memory_order_acquire);
    }
    void SetHostPID(uint32_t val) {
        hostPID_.store(val, std::memory_order_release);
    }

    bool GetRequestExit() const {
        return requestExit_.load(std::memory_order_acquire) != 0;
    }
    void SetRequestExit(bool val) {
        requestExit_.store(val ? 1u : 0u, std::memory_order_release);
    }

    bool GetDebugLogging() const {
        return debugLogging_.load(std::memory_order_acquire) != 0;
    }
    void SetDebugLogging(bool val) {
        debugLogging_.store(val ? 1u : 0u, std::memory_order_release);
    }

    LogLevel GetLogLevel() const {
        return static_cast<LogLevel>(logLevel_.load(std::memory_order_acquire));
    }
    void SetLogLevel(LogLevel val) {
        logLevel_.store(static_cast<uint32_t>(val), std::memory_order_release);
    }

    int32_t GetGpuPriority() const {
        return gpuPriority_.load(std::memory_order_acquire);
    }
    void SetGpuPriority(int32_t val) {
        gpuPriority_.store(val, std::memory_order_release);
    }

    int32_t GetCopyQueuePriority() const {
        return copyQueuePriority_.load(std::memory_order_acquire);
    }
    void SetCopyQueuePriority(int32_t val) {
        copyQueuePriority_.store(val, std::memory_order_release);
    }

    int32_t GetFenceWaitMode() const {
        return fenceWaitMode_.load(std::memory_order_acquire);
    }
    void SetFenceWaitMode(int32_t val) {
        fenceWaitMode_.store(val, std::memory_order_release);
    }

    bool GetUseGameQueue() const {
        return useGameQueue_.load(std::memory_order_acquire) != 0;
    }
    void SetUseGameQueue(bool val) {
        useGameQueue_.store(val ? 1u : 0u, std::memory_order_release);
    }

    // FPS Limiter Settings (Host -> Hook)
    struct FPSLimiterSettings {
    private:
        std::atomic<uint32_t> captureSyncEnabled_{0};
        std::atomic<int32_t> captureSyncMultiplier_{0};  // 1-8
        std::atomic<uint32_t> generalEnabled_{0};
        std::atomic<int32_t> generalFps_{0};
        std::atomic<int32_t> captureFps_{0};               // Video capture FPS (set when recording starts)
        std::atomic<uint32_t> useVFR_{0};                  // If true, limiter acts as passthrough
        std::atomic<uint32_t> captureSyncLimiterMode_{3};  // LimiterMode enum (default: kAuto=3)
        std::atomic<uint32_t> generalLimiterMode_{3};      // LimiterMode enum (default: kAuto=3)

    public:
        // Atomic accessors
        bool GetCaptureSyncEnabled() const {
            return captureSyncEnabled_.load(std::memory_order_acquire) != 0;
        }
        void SetCaptureSyncEnabled(bool val) {
            captureSyncEnabled_.store(val ? 1u : 0u, std::memory_order_release);
        }

        int32_t GetCaptureSyncMultiplier() const {
            return captureSyncMultiplier_.load(std::memory_order_acquire);
        }
        void SetCaptureSyncMultiplier(int32_t val) {
            captureSyncMultiplier_.store(val, std::memory_order_release);
        }

        bool GetGeneralEnabled() const {
            return generalEnabled_.load(std::memory_order_acquire) != 0;
        }
        void SetGeneralEnabled(bool val) {
            generalEnabled_.store(val ? 1u : 0u, std::memory_order_release);
        }

        int32_t GetGeneralFps() const {
            return generalFps_.load(std::memory_order_acquire);
        }
        void SetGeneralFps(int32_t val) {
            generalFps_.store(val, std::memory_order_release);
        }

        int32_t GetCaptureFps() const {
            return captureFps_.load(std::memory_order_acquire);
        }
        void SetCaptureFps(int32_t val) {
            captureFps_.store(val, std::memory_order_release);
        }

        bool GetUseVFR() const {
            return useVFR_.load(std::memory_order_acquire) != 0;
        }
        void SetUseVFR(bool val) {
            useVFR_.store(val ? 1u : 0u, std::memory_order_release);
        }

        uint32_t GetCaptureSyncLimiterMode() const {
            return captureSyncLimiterMode_.load(std::memory_order_acquire);
        }
        void SetCaptureSyncLimiterMode(uint32_t val) {
            captureSyncLimiterMode_.store(val, std::memory_order_release);
        }

        uint32_t GetGeneralLimiterMode() const {
            return generalLimiterMode_.load(std::memory_order_acquire);
        }
        void SetGeneralLimiterMode(uint32_t val) {
            generalLimiterMode_.store(val, std::memory_order_release);
        }
    } fpsLimiter;

    // Hook -> Host - shared texture ring.
    // Textures swap roles: hook writes to one while encoder reads from another
    // Hook writes, Host reads - use atomic accessors for thread safety
private:
    std::atomic<uint64_t> sharedHandles_[SHARED_TEXTURE_SLOT_COUNT]{};  // HANDLE cast to uint64_t
    std::atomic<uint64_t> fenceShareHandle_{0};
    std::atomic<uint64_t> transport_{0};  // process that began the generation << 32 | generation
    std::atomic<uint64_t> fenceValue_{0};
    std::atomic<int32_t> currentReadIndex_{0};
    std::atomic<int64_t> timestamp_{0};
    std::atomic<uint32_t> width_{0};
    std::atomic<uint32_t> height_{0};
    std::atomic<uint32_t> format_{0};  // DXGI_FORMAT
    std::atomic<int32_t> luidLowPart_{0};
    std::atomic<int32_t> luidHighPart_{0};
    std::atomic<uint32_t> luidSourcePid_{0};
    SessionSource source_;
    PresentedColorReports presentedColors_;

public:
    // Atomic accessors for shared texture handles
    uint64_t GetSharedHandle(int index) const {
        if (index < 0 || index >= SHARED_TEXTURE_SLOT_COUNT)
            return 0;
        return sharedHandles_[index].load(std::memory_order_acquire);
    }
    void SetSharedHandle(int index, uint64_t val) {
        if (index < 0 || index >= SHARED_TEXTURE_SLOT_COUNT)
            return;
        sharedHandles_[index].store(val, std::memory_order_release);
    }

    uint64_t GetFenceShareHandle() const {
        return fenceShareHandle_.load(std::memory_order_acquire);
    }
    void SetFenceShareHandle(uint64_t val) {
        fenceShareHandle_.store(val, std::memory_order_release);
    }

    // Shared capture transport generation: one value per set of published
    // texture/fence handles. A producer that re-creates its transport can be
    // handed the numeric handle values of the ones it just closed, so the
    // consumer must never identify a transport by handle value alone.
    //
    // Protocol (lock-free, seqlock-like):
    //  - The producer (ce::producer::Turn) calls BeginTransportGeneration() BEFORE storing the new
    //    handles and stamps every frame it publishes afterwards with the value
    //    returned (FrameSlot::transportGeneration).
    //  - The consumer reads the generation, then the handles, then the
    //    generation again (all acquire) and uses the handles only when both
    //    reads equal the frame's stamp. Observing any newer handle implies the
    //    second read already sees the newer generation.
    uint32_t GetTransportGeneration() const {
        return static_cast<uint32_t>(transport_.load(std::memory_order_acquire));
    }
    // `publisherPid` is the process whose handles follow (TransportReplacedByAnother).
    uint32_t BeginTransportGeneration(uint32_t publisherPid) {
        uint64_t before = transport_.load(std::memory_order_relaxed);
        for (;;) {
            const uint32_t generation = static_cast<uint32_t>(before) + 1;
            if (transport_.compare_exchange_weak(before, (static_cast<uint64_t>(publisherPid) << 32) | generation,
                                                 std::memory_order_acq_rel, std::memory_order_relaxed)) {
                return generation;
            }
        }
    }

    uint64_t GetFenceValue() const {
        return fenceValue_.load(std::memory_order_acquire);
    }
    void SetFenceValue(uint64_t val) {
        fenceValue_.store(val, std::memory_order_release);
    }

    int32_t GetCurrentReadIndex() const {
        return currentReadIndex_.load(std::memory_order_acquire);
    }
    void SetCurrentReadIndex(int32_t val) {
        currentReadIndex_.store(val, std::memory_order_release);
    }

    int64_t GetTimestamp() const {
        return timestamp_.load(std::memory_order_acquire);
    }
    void SetTimestamp(int64_t val) {
        timestamp_.store(val, std::memory_order_release);
    }

    uint32_t GetWidth() const {
        return width_.load(std::memory_order_acquire);
    }
    void SetWidth(uint32_t val) {
        width_.store(val, std::memory_order_release);
    }

    uint32_t GetHeight() const {
        return height_.load(std::memory_order_acquire);
    }
    void SetHeight(uint32_t val) {
        height_.store(val, std::memory_order_release);
    }

    uint32_t GetFormat() const {
        return format_.load(std::memory_order_acquire);
    }
    void SetFormat(uint32_t val) {
        format_.store(val, std::memory_order_release);
    }

    // What each hooked process presents, reported by itself (presented_color_reports.h).
    PresentedColorReports& PresentedColors() {
        return presentedColors_;
    }
    const PresentedColorReports& PresentedColors() const {
        return presentedColors_;
    }
    bool PresentsHDR(uint32_t pid) const {
        return presentedColors_.Of(pid) == PresentedColor::Hdr;
    }
    // What `pid` presents right now, by itself or through its split Vulkan renderer, independent of session ownership.
    SourcePresentation ReadProcessPresentation(uint32_t pid) const {
        if (pid == 0)
            return {};
        for (;;) {
            SourcePresentation now;
            now.source = {pid, 0};
            now.rendererPid = pid;
            const uint64_t claim = runtimeState.VulkanRendererClaimForClient(pid);
            if (claim != 0 && ce::vulkan_layer_claim::ClientPid(claim) == pid &&
                presentedColors_.Of(ce::vulkan_layer_claim::RendererPid(claim)) != PresentedColor::NotReported) {
                now.rendererPid = ce::vulkan_layer_claim::RendererPid(claim);
            }
            const PresentedSwapchain picture = presentedColors_.PictureOf(now.rendererPid);
            now.color = picture.color;
            now.window = picture.window;
            if (runtimeState.VulkanRendererClaimForClient(pid) == claim)
                return now;
        }
    }
    // What the game of this session presents, by itself or through its split renderer, which then has the last word.
    SourcePresentation ReadSourcePresentation() const {
        for (;;) {
            SourcePresentation now{GetSource()};
            now.rendererPid = now.source.pid;
            const uint64_t claim = runtimeState.VulkanRendererClaimForClient(now.source.pid);
            if (now.source && ce::vulkan_layer_claim::ClientPid(claim) == now.source.pid &&
                presentedColors_.Of(ce::vulkan_layer_claim::RendererPid(claim)) != PresentedColor::NotReported) {
                now.rendererPid = ce::vulkan_layer_claim::RendererPid(claim);
            }
            const PresentedSwapchain picture = presentedColors_.PictureOf(now.rendererPid);
            now.color = picture.color;
            now.window = picture.window;
            if (GetSource() == now.source && runtimeState.VulkanRendererClaimForClient(now.source.pid) == claim)
                return now;
        }
    }
    PresentedColor SourcePresentedColor() const {
        return ReadSourcePresentation().color;
    }
    bool SourcePresentsHDR() const {
        return SourcePresentedColor() == PresentedColor::Hdr;
    }
    // SharedFrameCaptureFlags of a frame whose own swapchain in `window` presents `color`, as `observer` sees it. What the process
    // presents (SourcePresentedColor) can be another swapchain's, a tool window's or the one before; a frame is only
    // labelled with it where its own swapchain leaves the question open.
    uint32_t FrameColorCaptureFlag(uint32_t pid, PresentedColor color, PresentedColorObserver observer, uint32_t window,
                                   uint64_t pixels = 0) const {
        return PresentedColorCaptureFlagOf(presentedColors_.FrameColor(pid, color, observer, window, pixels));
    }
    uint64_t ScreenshotRequestFor(uint32_t pid) const {
        const SourceClaim source = GetSource();
        const uint32_t target = runtimeState.screenshotTargetPid.load(std::memory_order_acquire);
        const uint32_t targetAttachment = runtimeState.screenshotTargetAttachment.load(std::memory_order_acquire);
        if (targetAttachment != 0 && (source.pid != target || source.attachment != targetAttachment))
            return 0;
        return runtimeState.ScreenshotRequestFor(pid, source.attachment);
    }
    bool ClaimScreenshotRequest(uint32_t pid, uint64_t requestId) {
        const SourceClaim source = GetSource();
        const uint32_t target = runtimeState.screenshotTargetPid.load(std::memory_order_acquire);
        const uint32_t targetAttachment = runtimeState.screenshotTargetAttachment.load(std::memory_order_acquire);
        if (targetAttachment != 0 && (source.pid != target || source.attachment != targetAttachment))
            return false;
        return runtimeState.ClaimScreenshotRequest(pid, requestId, source.attachment);
    }

    int32_t GetLuidLowPart() const {
        return luidLowPart_.load(std::memory_order_acquire);
    }
    void SetLuidLowPart(int32_t val) {
        luidLowPart_.store(val, std::memory_order_release);
    }

    int32_t GetLuidHighPart() const {
        return luidHighPart_.load(std::memory_order_acquire);
    }
    void SetLuidHighPart(int32_t val) {
        luidHighPart_.store(val, std::memory_order_release);
    }

    uint32_t GetLuidSourcePid() const {
        return luidSourcePid_.load(std::memory_order_acquire);
    }
    void SetLuidSourcePid(uint32_t val) {
        luidSourcePid_.store(val, std::memory_order_release);
    }

    // The game the session follows (session_source.h).
    SourceClaim GetSource() const {
        return source_.Get();
    }
    uint32_t GetSourcePid() const {
        return source_.Get().pid;
    }
    // A hook attached and makes its process the source, whoever was before.
    SourceClaim BeginSource(uint32_t pid, char* cancelledScreenshotEvent = nullptr,
                            size_t cancelledScreenshotEventCap = 0) {
        ForgetProcessBefore(pid, cancelledScreenshotEvent, cancelledScreenshotEventCap);
        const SourceClaim claim = source_.Begin(pid);
        CancelStalePendingScreenshot(cancelledScreenshotEvent, cancelledScreenshotEventCap);
        return claim;
    }
    // The same, unless a recording is made of another game: that one keeps the place, as its recording would stand still
    // without it. False then; TakeSourcePlace() tries again later.
    bool AttachSource(uint32_t pid, char* cancelledScreenshotEvent = nullptr,
                      size_t cancelledScreenshotEventCap = 0) {
        ForgetProcessBefore(pid, cancelledScreenshotEvent, cancelledScreenshotEventCap);
        return TakeSourcePlace(pid, cancelledScreenshotEvent, cancelledScreenshotEventCap);
    }
    bool TakeSourcePlace(uint32_t pid, char* cancelledScreenshotEvent = nullptr,
                         size_t cancelledScreenshotEventCap = 0) {
        if (!source_.BeginUnlessHeld(pid))
            return false;
        CancelStalePendingScreenshot(cancelledScreenshotEvent, cancelledScreenshotEventCap);
        return true;
    }
    // Before a frame of `source` goes into a recording, which keeps to its game from then on. False: another game has the
    // place, and the frame does not belong into the recording.
    bool HoldSource(const SourceClaim& source) {
        return source_.Hold(source);
    }
    // The recording has ended, or the next one has recorded nothing yet.
    void LetSourceGo() {
        source_.LetGo();
    }
    void SetSourcePid(uint32_t pid) {
        if (pid == 0) {
            if (source_.Release(source_.Get().pid))
                CancelStalePendingScreenshot();
        } else if (source_.Get().pid != pid) {
            source_.Begin(pid);
            CancelStalePendingScreenshot();
        }
    }
    // Makes `pid` the source when there is none: its game ended or went dormant while this one kept running.
    bool ClaimVacantSource(uint32_t pid) {
        return source_.ClaimVacant(pid);
    }
    // The hook of `pid` stops speaking for its process. What another game has published since stays.
    void ReleaseSource(uint32_t pid, char* cancelledScreenshotEvent = nullptr,
                       size_t cancelledScreenshotEventCap = 0) {
        presentedColors_.Withdraw(pid);
        if (source_.Release(pid))
            CancelStalePendingScreenshot(cancelledScreenshotEvent, cancelledScreenshotEventCap);
    }
    // The source's process has ended, and with it everything it published. False, and nothing touched, when the next
    // game had already taken its place.
    bool RetireSource(const SourceClaim& ended, char* cancelledScreenshotEvent = nullptr,
                      size_t cancelledScreenshotEventCap = 0) {
        if (!source_.Retire(ended))
            return false;
        presentedColors_.Withdraw(ended.pid);
        uint32_t adapterOwner = ended.pid;
        luidSourcePid_.compare_exchange_strong(adapterOwner, 0, std::memory_order_acq_rel);
        runtimeState.WithdrawScreenshotRequestOf(ended.pid, cancelledScreenshotEvent, cancelledScreenshotEventCap);
        return true;
    }
    // What ended processes left behind that never were the source, or are it no more. The host asks for it regularly.
    template <typename IsAlive>
    void RetireEndedProcesses(IsAlive&& isAlive) {
        presentedColors_.RetireEnded(isAlive);
        runtimeState.RetireEndedRenderers(isAlive);
        frameRing.RetireEndedWriter(isAlive);
    }
    // Whether `pid` is the session's source, or the renderer that presents for it (Portal RTX: NvRemixBridge.exe).
    bool SpeaksForSource(uint32_t pid) const {
        return SpeaksFor(pid, GetSourcePid());
    }
    bool SpeaksFor(uint32_t pid, uint32_t source) const {
        if (pid == 0 || source == 0)
            return false;
        return pid == source || runtimeState.IsVulkanRendererForClient(pid, source);
    }

    // Whether frames of `pid` are the session's, so it may write to the frame ring and publish its textures and adapter.
    // Another hooked game sees the recording just as well. Without a source, whoever presents may.
    bool MayProduceFrames(uint32_t pid) const {
        return pid != 0 && (GetSourcePid() == 0 || SpeaksForSource(pid));
    }
    // Whether `pid` is a child process that presents for a hooked game. It never becomes the source itself: the game's
    // name and settings are its parent's.
    bool IsSplitRenderer(uint32_t pid) const {
        return runtimeState.IsVulkanSplitRenderer(pid);
    }
    // MayProduceFrames for a process that has a frame to write now: without a source it becomes the source, so of two
    // games in the background only the first one is recorded.
    SourceClaim TakeProduction(uint32_t pid) {
        SourceClaim source = GetSource();
        if (!source && !IsSplitRenderer(pid) && ClaimVacantSource(pid))
            source = GetSource();
        return SpeaksFor(pid, source.pid) ? source : SourceClaim{};
    }
    // Whether a recording wants video of `pid`.
    bool InjectVideoWantedFrom(uint32_t pid) const {
        return runtimeState.IsInjectVideoCaptureRequested() && MayProduceFrames(pid);
    }

    // The adapter `pid` renders with, for media and the sensors. Every hooked process offers its own again and again; that
    // of one the session does not follow is not taken. Returns whether it is news.
    bool PublishAdapter(uint32_t pid, int32_t luidLow, int32_t luidHigh) {
        if (!MayProduceFrames(pid))
            return false;
        const bool changed = GetLuidLowPart() != luidLow || GetLuidHighPart() != luidHigh || GetLuidSourcePid() != pid;
        if (changed) {
            SetLuidLowPart(luidLow);
            SetLuidHighPart(luidHigh);
            SetLuidSourcePid(pid);
        }
        return changed;
    }

    // Whether another process has published its textures over those `pid` published as `generation`, although `pid` is
    // the source (again): the game that did has ended, and its handles are what media would open. Not to be told from
    // GetLuidSourcePid(): every hooked process keeps publishing its adapter for the sensors, textures or not.
    bool TransportReplacedByAnother(uint32_t pid, uint32_t generation) const {
        const uint64_t transport = transport_.load(std::memory_order_acquire);
        return generation != 0 && static_cast<uint32_t>(transport) != generation &&
               static_cast<uint32_t>(transport >> 32) != pid && MayProduceFrames(pid);
    }

private:
    // A process id may have been another game's: its report would speak for the new one until that presents, and a
    // screenshot asked of it would show the new one.
    void ForgetProcessBefore(uint32_t pid, char* cancelledScreenshotEvent = nullptr,
                             size_t cancelledScreenshotEventCap = 0) {
        presentedColors_.Withdraw(pid);
        runtimeState.WithdrawScreenshotRequestOf(pid, cancelledScreenshotEvent, cancelledScreenshotEventCap);
    }

    void CancelStalePendingScreenshot(char* cancelledScreenshotEvent = nullptr,
                                      size_t cancelledScreenshotEventCap = 0) {
        const SourceClaim source = GetSource();
        runtimeState.CancelPendingScreenshotIfNotFor(source.pid, source.attachment, cancelledScreenshotEvent,
                                                     cancelledScreenshotEventCap);
    }

public:
    // Whether the textures in shared memory are those `pid` published as `generation`. 0 is that of a layout into which
    // nobody has published any.
    bool TransportInPlace(uint32_t pid, uint32_t generation) const {
        const uint64_t transport = transport_.load(std::memory_order_acquire);
        return static_cast<uint32_t>(transport) == generation &&
               (generation == 0 || static_cast<uint32_t>(transport >> 32) == pid);
    }
    // Whether the textures in shared memory are any of `pid`.
    bool TransportIsOf(uint32_t pid) const {
        return pid != 0 && static_cast<uint32_t>(transport_.load(std::memory_order_acquire) >> 32) == pid;
    }

    CaptureState runtimeState;

    using SharedSystemMetrics = ::SharedSystemMetrics;
    SharedSystemMetrics systemMetrics;

    // Actual screen-change timestamps collected out of process. Presentation
    // timing remains process-local and is used whenever this stream is not
    // selected or not healthy.
    SharedDisplayTiming displayTiming;

    // DLSS State (Hook -> Host)
    struct DLSSState {
        std::atomic<bool> srActive{false};
        std::atomic<bool> rrActive{false};
        std::atomic<char> srPreset{'?'};       // 'A'-'K' or '?'
        std::atomic<char> rrPreset{'?'};       // 'A'-'G' or '?'
        std::atomic<float> renderScale{0.0f};  // e.g. 1.5 for Quality (100/66)
        std::atomic<int32_t> versionMajor{0};
        std::atomic<int32_t> versionMinor{0};
        std::atomic<int32_t> versionPatch{0};
        std::atomic<int32_t> qualityMode{-1};   // -1=Unknown, 0=Perf, 1=Bal, 2=Qual,
                                                // 3=UltraPerf, 4=UltraQual, 5=DLAA
        // PID-tagged and coherent: the Vulkan layer may outlive the hook that
        // published this state, and active/multiplier must never be read from
        // different updates. A split renderer accepts either half of its exact
        // renderer/client claim; the next unrelated game accepts neither.
        std::atomic<uint64_t> fgPublication{0};

        void PublishFGState(uint32_t publisherPid, bool active, int32_t multiplier) {
            fgPublication.store(
                ce::owned_publication::Make(
                    publisherPid, ce::dlss_fg_publication::MakePayload(active, multiplier)),
                std::memory_order_release);
        }

        ce::dlss_fg_publication::Snapshot ReadFGStateForProcess(
            uint32_t processPid, uint64_t vulkanClaim) const {
            const uint64_t publication = fgPublication.load(std::memory_order_acquire);
            ce::dlss_fg_publication::Snapshot snapshot;
            snapshot.publisherPid = ce::owned_publication::OwnerPid(publication);
            const bool directPublisher = processPid != 0 && snapshot.publisherPid == processPid;
            const bool claimedTreePublisher =
                ce::vulkan_layer_claim::BelongsToProcess(vulkanClaim, processPid) &&
                (snapshot.publisherPid == ce::vulkan_layer_claim::RendererPid(vulkanClaim) ||
                 snapshot.publisherPid == ce::vulkan_layer_claim::ClientPid(vulkanClaim));
            snapshot.belongsToProcessTree = directPublisher || claimedTreePublisher;
            if (snapshot.belongsToProcessTree) {
                const uint32_t payload = ce::owned_publication::Payload(publication);
                snapshot.active = ce::dlss_fg_publication::Active(payload);
                snapshot.multiplier = ce::dlss_fg_publication::Multiplier(payload);
            }
            return snapshot;
        }
    } dlssState;

    // Runtime-override outcome (Hook -> Host)
    //
    // A configured `dlss_*_dll_path` / `streamline_dll_path` can be refused at
    // runtime for reasons the user cannot see from the host side: the game's
    // Streamline runtime may already have resolved its core from the driver's
    // OTA model repository, the configured runtime may speak the other
    // Streamline generation, or the module may already be mapped from another
    // file. The hook refuses correctly in all three cases, but until this
    // publication existed the only evidence was one line in hook_debug.log, so
    // a user who had configured an override silently ran without it.
    //
    // PID-tagged like the FG publication: a split renderer or a stale peer must
    // never have its refusal attributed to this process's profile.
    struct RuntimeOverrideStatus {
        std::atomic<uint64_t> refusal{0};

        void PublishRefusal(uint32_t publisherPid, uint32_t reason) {
            // First refusal wins. Later ones are consequences of the same
            // decision (every subsequent sl.* plugin is refused for the core
            // that was already observed), so overwriting would replace the
            // cause with its own echo.
            uint64_t expected = 0;
            refusal.compare_exchange_strong(expected, ce::owned_publication::Make(publisherPid, reason),
                                            std::memory_order_release, std::memory_order_relaxed);
        }

        void Clear() {
            refusal.store(0, std::memory_order_release);
        }

        uint32_t ReadReasonForProcess(uint32_t processPid) const {
            const uint64_t published = refusal.load(std::memory_order_acquire);
            if (published == 0 || processPid == 0 || ce::owned_publication::OwnerPid(published) != processPid) {
                return kRuntimeOverrideRefusalNone;
            }
            return ce::owned_publication::Payload(published);
        }
    } runtimeOverrideStatus;

    // Encoder queue monitoring (Host -> Hook)
    // Hook skips frames when throttleCapture is true to let encoder catch up
    std::atomic<bool> throttleCapture{false};    // True = encoder falling behind, skip frames
    std::atomic<uint32_t> encoderQueueDepth{0};  // Current pending frames in encoder queue

    EncoderTextures encoderTextures;

    // Frame ring buffer for lossless capture
    FrameRingBuffer frameRing;

    // Logging Ring Buffer (MPSC: Producers=Hook threads, Consumer=LoggerService)
    struct LogBuffer {
        static constexpr uint32_t SLOT_COUNT = 128;
        static constexpr uint32_t SLOT_SIZE = 512;

        char buffer[SLOT_COUNT][SLOT_SIZE]{};
        std::atomic<uint8_t> committed[SLOT_COUNT]{};     // Set to 1 after slot is fully written
        alignas(64) std::atomic<uint32_t> writeIndex{0};  // Shared across threads, only written by Hook
        alignas(64) std::atomic<uint32_t> readIndex{0};   // Only written by discrete Logger process
        std::atomic<uint32_t> overflowCount{0};           // Tracks lost log entries
    } logs;

    // Shmem Fallback Metadata
private:
    std::atomic<uint32_t> shmemMappingCreated_{0};
    std::atomic<uint32_t> shmemMappingSize_{0};  // Size of the separate mapping

public:
    bool GetShmemMappingCreated() const {
        return shmemMappingCreated_.load(std::memory_order_acquire) != 0;
    }
    void SetShmemMappingCreated(bool val) {
        shmemMappingCreated_.store(val ? 1u : 0u, std::memory_order_release);
    }

    uint32_t GetShmemMappingSize() const {
        return shmemMappingSize_.load(std::memory_order_acquire);
    }
    void SetShmemMappingSize(uint32_t val) {
        shmemMappingSize_.store(val, std::memory_order_release);
    }

    // Benchmark Coordination (Host -> Hook)
    struct SharedBenchmarkState {
        std::atomic<uint64_t> toggleSeq{0};
        std::atomic<uint32_t> startDelaySeconds{0};
        std::atomic<uint32_t> durationSeconds{0};
        char outputDir[MAX_PATH]{};
        char profileName[64]{};
    } benchmark;

    // Cache Invalidation
    std::atomic<uint32_t> configVersion{0};  // Incremented when config changes
};

#pragma pack(pop)
