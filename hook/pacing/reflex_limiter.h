#pragma once
// Reflex/Low-Latency FPS Limiter
//
// Resolves NvAPI_D3D_SetSleepMode and NvAPI_D3D_Sleep from nvapi64.dll and
// proactively pushes minimumIntervalUs to enforce an FPS cap through the
// driver's low-latency pipeline. The normal CE-owned limiter path calls the
// original NvAPI entrypoints directly and intentionally avoids patching
// nvapi64.dll code bytes, because some DLSS FG integrations validate those
// prologues during Reflex setup.
//
// Flow:
//   1. Init() resolves NvAPI function pointers via nvapi_QueryInterface
//   2. SetDevice() provides the D3D device from our Present hooks
//   3. SetTargetFps() + PushFpsLimit() pushes minimumIntervalUs to the driver
//   4. Sleep() can ask the driver's NvAPI_D3D_Sleep() to pace a CE-owned frame
//   5. Optional inline detours exist only for explicit native-call diagnostics
//
// Game Activation Detection:
//   Modern Streamline Reflex activation and sleep calls are observed in
//   streamline_hook.cpp. Direct NvAPI SetSleepMode/Sleep detours remain
//   available but are not installed by default, because returning wrapper
//   pointers or patching NvAPI prologues can trip integrity checks.
//
// Translation Wrapper Gate:
//   A device implemented by a d3d11.dll that is not Microsoft's has no NVIDIA
//   D3D11 device behind it, so no NvAPI D3D entry point can pace it. Once
//   SuppressForTranslationWrapper runs for such an implementation, every Direct3D
//   path below stays inert in this DLL, and the Vulkan layer may not create NvAPI
//   Vulkan state of its own. The Vulkan path the application itself opens is not
//   covered by that: a title that asks for Reflex through dxvk-nvapi drives
//   VK_NV_low_latency2, that consumer exists, and it keeps pacing.
//   See reflex_limiter_detail/translation_wrapper.h.

// clang-format off
#include <windows.h>
#include "hook/runtime/hook_clock.h"
// clang-format on
#include <intrin.h>
#include <atomic>
#include <cstring>
#include "hook/d3d12/dx12_hook.h"
#include "hook/fg/fg_detection.h"
#include "fps_limiter_policy.h"
#include "hook/runtime/hook_common.h"
#include "hook/ngx/flip_metering_bridge.h"
#include "hook/ngx/ngx_drs_override.h"
#include "hook/overlay/overlay_compat.h"
#include "hook/metrics/perf_logger.h"
#include "reflex_defs.h"
#include "hook/streamline/streamline_runtime_policy.h"
#include "hook/metrics/system_latency_frame_begin.h"

// IAT hook infrastructure for game activation detection.
// Only available in the Hook DLL build, not in the Vulkan Layer.
#if defined(BUILDING_CAPTURE_HOOK) && !defined(VK_LAYER_CE_OVERLAY)
#include "hook/hooking/iat_hook.h"
#include "hook/hooking/inline_hook.h"
#define REFLEX_IAT_HOOK_AVAILABLE 1
#else
#define REFLEX_IAT_HOOK_AVAILABLE 0
#endif

class ReflexLimiter {
public:
    // Resolve NvAPI function pointers from nvapi64.dll.
    // Returns true if nvapi64.dll is loaded and functions were resolved.
    // Safe to call multiple times — will re-check if nvapi64.dll loads later.
    bool Init();

    // Provide the D3D device from our Present hooks. Must be called before
    // PushFpsLimit() can work. Safe to call repeatedly (stores latest).
    //
    // A device is also the only place this limiter learns whether it may pace at
    // all: what it needs to know is whose device this is, not what the process
    // happens to have mapped. See NoteDeviceImplementation.
    void SetDevice(IUnknown* device) {
        ProbeDeviceImplementation(device);
        if (IsTranslationWrapperSuppressed()) {
            // Never keep a device a replaced D3D implementation handed us:
            // HasDevice() gates the native push/pull paths, and none of them may
            // run for it.
            lastDevice_ = nullptr;
            return;
        }
        if (device && lastDevice_ != device) {
            lastPushedIntervalUs_.store(UINT32_MAX, std::memory_order_release);
            manualRearmBeforeNextPush_.store(true, std::memory_order_release);
            if (targetIntervalUs_.load(std::memory_order_acquire) != 0) {
                HookLogImportant("ReflexLimiter: Device supplied for native pacing (device=%p)", device);
            }
        }
        lastDevice_ = device;
    }

    bool HasDevice() const {
        return lastDevice_ != nullptr;
    }

    // Give the paced device back without claiming anything else: the implementation fact stays what
    // it was and no interval is touched. The detach path calls this before it clears the interval,
    // so that clear degrades to bookkeeping instead of reaching NvAPI_D3D_SetSleepMode with a
    // pointer nothing owns any more.
    void DetachDevice() {
        lastDevice_ = nullptr;
    }

    // Answer "whose device is this" from a device another path created, without taking it over.
    // Every Direct3D creation hook publishes each device it sees here so the fact is known before
    // the first frame, and that is all a creation-time hand-over may do: a side device - a feature
    // probe, a decoder, a second adapter - must never become the device NvAPI paces, and because
    // no reference is held, a device the game already released would be paced through a stale
    // pointer. The pacing device stays the one the presenting path hands to SetDevice().
    void ProbeDeviceImplementation(IUnknown* device);

    // Set the target FPS for Reflex-based limiting. 0 = disable override and
    // actively clear the previously pushed driver interval when possible.
    void SetTargetFps(int fps);

    uint32_t GetTargetIntervalUs() const {
        return targetIntervalUs_.load(std::memory_order_acquire);
    }

    // The millisecond clock the recency checks below read. Unset - always,
    // outside the tests - it is GetTickCount64. The FPS limiter decides
    // whether DLSS-G pacing is confirmed by asking whether the game slept
    // within the last 500 ms, so on the real clock a load spike between a test
    // marking the sleep and calling Apply() changed the limiter's decision.
    // FpsLimiterTest drives this from its virtual clock instead.
    struct TickSource {
        void* context = nullptr;
        ULONGLONG (*nowMs)(void* context) = nullptr;
    };
    void SetTickSourceForTesting(const TickSource& source) {
        tickSource_ = source.nowMs ? source : TickSource{};
    }

    void MarkNativePacingSignal() {
        lastNativePacingSignalTick_.store(NowTickMs(), std::memory_order_release);
    }

    bool HasRecentNativePacingSignal(uint32_t maxAgeMs) const {
        const ULONGLONG lastTick = lastNativePacingSignalTick_.load(std::memory_order_acquire);
        if (lastTick == 0) {
            return false;
        }
        const ULONGLONG now = NowTickMs();
        return now >= lastTick && (now - lastTick) <= maxAgeMs;
    }

    void MarkGameSleep(const char* sourceName = nullptr) {
        const ULONGLONG now = NowTickMs();
        const ULONGLONG previous = lastGameSleepTick_.exchange(now, std::memory_order_acq_rel);
        gameSleepObserved_.store(true, std::memory_order_release);
        lastGameSleepThreadId_.store(GetCurrentThreadId(), std::memory_order_release);
        gameSleepCount_.fetch_add(1, std::memory_order_acq_rel);
        if (previous == 0) {
            HookLogImportant("ReflexLimiter: Game called Reflex Sleep via %s",
                             sourceName && sourceName[0] ? sourceName : "unknown");
        }
    }

    bool HasRecentGameSleep(uint32_t maxAgeMs) const {
        const ULONGLONG lastTick = lastGameSleepTick_.load(std::memory_order_acquire);
        if (lastTick == 0) {
            return false;
        }
        const ULONGLONG now = NowTickMs();
        return now >= lastTick && (now - lastTick) <= maxAgeMs;
    }

    bool HasObservedGameSleep() const {
        return gameSleepObserved_.load(std::memory_order_acquire);
    }

    uint32_t GetGameSleepCount() const {
        return gameSleepCount_.load(std::memory_order_acquire);
    }

    // The thread of the latest game Sleep (0: none yet). A present on another thread is asynchronous to it.
    DWORD GetLastGameSleepThreadId() const {
        return lastGameSleepThreadId_.load(std::memory_order_acquire);
    }

    void ResetGameSleepObservation() {
        lastNativePacingSignalTick_.store(0, std::memory_order_release);
        lastGameSleepTick_.store(0, std::memory_order_release);
        gameSleepObserved_.store(false, std::memory_order_release);
        gameSleepCount_.store(0, std::memory_order_release);
        lastGameSleepThreadId_.store(0, std::memory_order_release);
    }

    void ConfigureHybridPacing(int64_t qpcFreq, int fps, int cadenceScale);

    void DisableHybridPacing() {
        hybridIntervalTicks_.store(0, std::memory_order_release);
        hybridTargetTick_.store(0, std::memory_order_release);
        hybridQpcFrequency_.store(0, std::memory_order_release);
    }

    void ApplyHybridPacingBeforeNativeSleep();

    // Streamline's slReflexSleep can call the NvAPI Sleep entry point that CE
    // also observes. Treat that nested traversal as one logical game sleep:
    // only the outermost boundary owns hybrid pacing and commits activity
    // evidence after the complete call succeeds.
    bool BeginGameSleepBoundary(const char* sourceName = nullptr) {
        const uint32_t previousDepth = s_GameSleepBoundaryDepth_++;
        if (previousDepth == 0) {
            ApplyHybridPacingBeforeNativeSleep();
            return true;
        }

        const uint32_t count = coalescedNestedGameSleepCount_.fetch_add(1, std::memory_order_relaxed) + 1;
        if (count <= 8 || (count % 1024) == 0) {
            HookLogImportant("ReflexLimiter: Coalesced nested %s sleep boundary (depth=%u count=%u)",
                             sourceName && sourceName[0] ? sourceName : "unknown", previousDepth + 1, count);
        }
        return false;
    }

    void EndGameSleepBoundary(bool ownsBoundary, bool succeeded, const char* sourceName = nullptr) {
        if (s_GameSleepBoundaryDepth_ == 0) {
            const uint32_t count = unmatchedGameSleepBoundaryCount_.fetch_add(1, std::memory_order_relaxed) + 1;
            if (count <= 4) {
                HookLogImportant("ReflexLimiter: Unmatched %s sleep boundary end (count=%u)",
                                 sourceName && sourceName[0] ? sourceName : "unknown", count);
            }
            return;
        }

        --s_GameSleepBoundaryDepth_;
        if (!ownsBoundary) {
            return;
        }
        if (s_GameSleepBoundaryDepth_ != 0) {
            const uint32_t count = unmatchedGameSleepBoundaryCount_.fetch_add(1, std::memory_order_relaxed) + 1;
            if (count <= 4) {
                HookLogImportant("ReflexLimiter: Outermost %s sleep ended with nested depth=%u (count=%u)",
                                 sourceName && sourceName[0] ? sourceName : "unknown",
                                 s_GameSleepBoundaryDepth_, count);
            }
            s_GameSleepBoundaryDepth_ = 0;
            return;
        }
        if (!succeeded) {
            return;
        }
        // A game samples input immediately after its low-latency wait returns,
        // so this is the closest observable simulation start without
        // game-owned markers, and it is what makes the PC-latency estimate
        // sensitive to the low-latency mode instead of modelling a fixed frame
        // of CPU work either way. Recorded independently of CE's own limiter
        // activation: the game slept regardless of whether CE paces it.
        ce::system_latency::NoteFrameBegin(PerfLogger::GetQpcUs(),
                                           ce::system_latency::FrameBeginKind::LowLatencySleepReturn,
                                           GetCurrentThreadId());
        if (IsGameActivated()) {
            MarkGameSleep(sourceName);
            MarkNativePacingSignal();
        }
    }

    uint32_t GetCoalescedNestedGameSleepCount() const {
        return coalescedNestedGameSleepCount_.load(std::memory_order_acquire);
    }

    // Returns true if we've successfully pushed an FPS limit via Reflex.
    // This means: functions resolved + device set + last push succeeded.
    bool IsActive() const {
        return pushSucceeded_.load(std::memory_order_acquire);
    }

    // Whose device this limiter may pace. Unknown until a device has been handed over:
    // Init() then defers instead of resolving NvAPI blind, because a hook installed for a
    // process whose device later turns out to be a replacement's cannot be taken back.
    enum class Implementation : uint8_t {
        kUnknown = 0,
        kNative = 1,
        kTranslationWrapper = 2,
    };

    Implementation GetImplementation() const {
        return static_cast<Implementation>(implementationFact_.load(std::memory_order_acquire));
    }

    bool IsImplementationKnown() const {
        return GetImplementation() != Implementation::kUnknown;
    }

    // Returns true if NvAPI functions are resolved for a device this limiter may pace.
    // Does NOT guarantee PushFpsLimit will succeed (need device too). While the
    // implementation is unknown this is false: nothing has been resolved yet.
    bool IsAvailable() const {
        return available_.load(std::memory_order_acquire) && GetImplementation() == Implementation::kNative;
    }

    bool AreInlineHooksInstalled() const {
        return directSetSleepModeHooked_ || directSleepHooked_ || directQueryInterfaceHooked_;
    }

    // Native low-latency pacing is impossible for a present path whose D3D
    // implementation is not Microsoft's: NvAPI_D3D_SetSleepMode/Sleep and the
    // nvapi_QueryInterface wrappers pace the device they are handed, and a
    // replacement d3d11.dll (DXVK, DXUP, any future D3D11 shim) has no NVIDIA
    // D3D11 device behind it. Driving NvAPI there anyway is what ran next to the
    // game's repeating 0xC0000420 assertion storm (session 20261026, Heroes of
    // the Storm on DXVK d3d11/dxgi).
    //
    // The fact is established per implementation, never from "a wrapper is mapped
    // in this process": NoteDeviceImplementation answers it from the device this
    // limiter is handed, the Vulkan layer from its instance engine name, and a
    // native D3D12 title that also maps a wrapper's d3d11.dll keeps its own native
    // pacing. Setting it makes every Reflex entry point inert in this DLL for the
    // rest of the process: no NvAPI resolve, no nvapi_QueryInterface hook, no
    // Init(), no PushFpsLimit(), no Sleep(). Sticky, also across Shutdown().
    // Consequence of the latch being per DLL rather than per path: once any device
    // proved to be a replacement's, the other API's native path in this process is
    // inert too - one limiter paces one present path, and installed hook work cannot be
    // taken back. A game that presents natively never hands over a device from a
    // replacement d3d11.dll, so this is the direction that cannot pace a device it must
    // not.
    void SuppressForTranslationWrapper(const char* wrapperName);

    bool IsTranslationWrapperSuppressed() const {
        return GetImplementation() == Implementation::kTranslationWrapper;
    }

    // The Vulkan layer's own evidence for the same fact: the engine name the application put into
    // VkApplicationInfo, which the layer already reads at vkCreateInstance. A D3D->Vulkan
    // translation layer's name describes a present path no NVIDIA D3D device is behind; any other
    // name describes a Vulkan-native application whose D3D11 implementation nothing replaced, and
    // answering the fact from it is what serves a process that has no Direct3D device to hand
    // over. An absent or empty name is not an answer and leaves the fact unknown.
    void NoteVulkanInstanceEngineName(const char* engineName);

    void SetManualLimiterConfiguredOrActive(bool configured);
    bool IsManualLimiterConfiguredOrActive() const;
    void EnsureGameOwnedReflexHooks();

    // Arms only the filtered nvapi_QueryInterface resolution path (dynamic
    // GetProcAddress entry plus IAT patch) without enabling any Reflex-specific
    // behavior. Consumers that merely need to observe or wrap an NvAPI pointer -
    // currently the DLSS FG render-preset override - use this so a single hook
    // owns that export.
    void EnsureNvApiQueryInterfaceInterception();

#ifdef CE_UNIT_TESTS
    void TestInstallSetSleepModeForUnitTest(PFN_NvAPI_D3D_SetSleepMode setSleepMode, IUnknown* device) {
        Shutdown();
        origSetSleepMode_ = setSleepMode;
        realSetSleepModeForHook_ = setSleepMode;
        lastDevice_ = device;
        available_.store(setSleepMode != nullptr, std::memory_order_release);
        inited_.store(setSleepMode != nullptr, std::memory_order_release);
        // The stub stands in for a resolved driver behind a device that said "native". A
        // replacement implementation already forbade pacing, so it never becomes native.
        if (GetImplementation() != Implementation::kTranslationWrapper) {
            implementationFact_.store(static_cast<uint8_t>(Implementation::kNative), std::memory_order_release);
        }
    }

    // The fact is process-lifetime by design, so a suite that proves both sides needs one
    // seam that reopens it. Never reachable in a product build.
    void TestClearImplementationFactForUnitTest() {
        implementationFact_.store(static_cast<uint8_t>(Implementation::kUnknown), std::memory_order_release);
        reflexResolutionDeferred_.store(false, std::memory_order_release);
    }

    // The state of a process that has met no device yet: no fact, no driver pointers, and none of
    // the process-wide answers an earlier hand-over left behind. The probed-device set answers once
    // per device pointer and the deferral budget is spent once per process, so a suite that reused
    // one fake device would otherwise decide its own order: the second test to hand that device over
    // probes nothing. A request made before the fact was known has no place in a fresh process either.
    void TestResetImplementationForUnitTest() {
        Shutdown();
        available_.store(false, std::memory_order_release);
        inited_.store(false, std::memory_order_release);
        origSetSleepMode_ = nullptr;
        realSetSleepModeForHook_ = nullptr;
        origSleep_ = nullptr;
        realSleepForHook_ = nullptr;
        origQueryInterface_ = nullptr;
        nvapiResolutionAttempts_.store(0, std::memory_order_release);
        deferredResolutionAttempts_.store(0, std::memory_order_release);
        for (auto& probedDevice : probedDevices_) {
            probedDevice.store(nullptr, std::memory_order_release);
        }
        queryInterfaceInterceptionRequested_.store(false, std::memory_order_release);
        TestClearImplementationFactForUnitTest();
    }

    // Init() reaches the nvapi64 lookup only once the fact is known, so this counts the
    // resolutions a test can observe; a deferred Init adds nothing.
    uint32_t TestGetNvapiResolutionAttemptsForUnitTest() const {
        return nvapiResolutionAttempts_.load(std::memory_order_acquire);
    }

    // A request the gate could not serve yet: pending means "wanted, not installed".
    bool TestIsQueryInterfaceInterceptionPendingForUnitTest() const {
        return queryInterfaceInterceptionRequested_.load(std::memory_order_acquire);
    }

    // The device route needs a device implemented by a replacement d3d11.dll, which
    // a test cannot load; this feeds the same sink with the path it would resolve.
    // The policy cases describe a wrapper that translates to Vulkan; the proxy side of the
    // discriminator is pinned in the policy test, which drives it directly.
    void TestNoteD3D11ImplementationPathForUnitTest(const char* implementationPath) {
        NoteD3D11ImplementationPath(implementationPath, true);
    }
#endif

    bool ClearFpsLimit();

    // Directly push our FPS limit to the driver's Reflex pipeline.
    // Returns true if the SetSleepMode call succeeded.
    bool PushFpsLimit();

    bool Sleep();

    // Intercept a SetSleepMode call (for IAT hook integration).
    // When installed as a detour, this detects when the game activates Reflex.
    NvAPI_Status InterceptSetSleepMode(IUnknown* pDev, NV_SET_SLEEP_MODE_PARAMS* pParams);

    // Returns true if the game has activated Reflex (called SetSleepMode with bLowLatencyMode=true)
    bool IsGameActivated() const {
        return gameActivated_.load(std::memory_order_acquire);
    }

    // Set game activation state (used by Streamline hook to detect Reflex activation)
    void SetGameActivated(bool activated) {
        bool wasActive = gameActivated_.exchange(activated, std::memory_order_acq_rel);
        if (activated && !wasActive) {
            ResetGameSleepObservation();
            HookLogImportant("ReflexLimiter: Game ACTIVATED Reflex (via Streamline)");
        } else if (!activated && wasActive) {
            HookLogImportant("ReflexLimiter: Game DEACTIVATED Reflex (via Streamline)");
        }
        if (!activated) {
            ResetGameSleepObservation();
        }
    }

    void Shutdown();

    // Get original function pointers (for pass-through when not overriding)
    PFN_NvAPI_D3D_SetSleepMode GetOrigSetSleepMode() const {
        return origSetSleepMode_;
    }
    PFN_NvAPI_D3D_Sleep GetOrigSleep() const {
        return origSleep_;
    }

#if REFLEX_IAT_HOOK_AVAILABLE
    // The address consumers should call instead of the driver's nvapi_QueryInterface, or null
    // while that detour has nothing to forward to (it returns null for every id then, so it must
    // never be handed out before the driver export is known).
    void* QueryInterfaceDetourIfReady() const {
        return origQueryInterface_ ? reinterpret_cast<void*>(&ReflexDetour_QueryInterface) : nullptr;
    }
#endif

    void EnsureNvAPIHooksInstalled();

    // Detour for NvAPI_D3D_SetSleepMode — detects game activation.
    // Only available in the Hook DLL build.
#if REFLEX_IAT_HOOK_AVAILABLE
    static void* __cdecl ReflexDetour_QueryInterface(uint32_t functionId);

    static NvAPI_Status __cdecl ReflexDetour_SetSleepMode(IUnknown* pDev, NV_SET_SLEEP_MODE_PARAMS* pParams);

    // Detour for NvAPI_D3D_Sleep — detects whether the game actually uses native pacing.
    static NvAPI_Status __cdecl ReflexDetour_Sleep(IUnknown* pDev);
#endif

private:
    ULONGLONG NowTickMs() const {
        return tickSource_.nowMs ? tickSource_.nowMs(tickSource_.context) : ce::hook_clock::TickCount64();
    }
    TickSource tickSource_{};  // see SetTickSourceForTesting

    static bool IsSystemModulePath(const char* path);
    static bool IsCaptureHookModulePath(const char* path);

    // Answers "who implements this device" and records the answer, reporting whether it is one: true
    // for a native or a replacement decision, false when the probe decided nothing. A device the probe
    // cannot resolve (an opaque handle, a module gone, a truncated path) leaves the fact unknown so
    // the next hand-over asks again: a failed probe is not an answer, and caching it would be.
    bool NoteDeviceImplementation(IUnknown* device);
    bool NoteD3D11ImplementationPath(const char* implementationPath, bool presentsThroughVulkan);

    // Asks the resident Vulkan layer for the application's engine name while the fact is still
    // unknown, and reports whether it answered. A process that presents on Vulkan hands over no
    // Direct3D device, so this name is the only evidence it ever gives - and it has to be asked for
    // at more than one moment: the instance can be created after nvapi64.dll has loaded.
    bool TryResolveImplementationFromVulkanLayer();

    // The probed-device set. A device in it has already produced an answer, so a repeated hand-over
    // costs one comparison instead of the whole probe.
    bool IsRecentlyProbedDevice(IUnknown* device) const;
    void RememberProbedDevice(IUnknown* device);

    // The one place a non-wrapper answer is published, with the deferred work that answer
    // unblocks (the NvAPI resolution and a QueryInterface interception that was requested
    // before the fact was known).
    void NoteNativeImplementation(const char* evidence);
    void InstallQueryInterfaceInterceptionIfWanted();

#if REFLEX_IAT_HOOK_AVAILABLE
    void RegisterQueryInterfaceHook();
    bool ShouldReturnWrapperToCaller(const void* callerAddress, char* callerPath, size_t callerPathLen,
                                     const char** reasonOut) const;
#endif

    NV_SET_SLEEP_MODE_PARAMS BuildSleepModeParams(uint32_t intervalUs, bool forceLowLatency) const;

    PFN_NvAPI_D3D_SetSleepMode GetForwardSetSleepMode() const {
        return realSetSleepModeForHook_ ? realSetSleepModeForHook_ : origSetSleepMode_;
    }

    PFN_NvAPI_D3D_Sleep GetForwardSleep() const {
        return realSleepForHook_ ? realSleepForHook_ : origSleep_;
    }

    void ForceLowLatencyResetBeforeManualPush(PFN_NvAPI_D3D_SetSleepMode forwardSetSleepMode, uint32_t nextIntervalUs);

    std::atomic<bool> inited_{false};
    std::atomic<bool> available_{false};
    std::atomic<bool> pushSucceeded_{false};
    std::atomic<bool> sleepSucceeded_{false};
    std::atomic<bool> gameActivated_{false};  // True when game calls SetSleepMode with bLowLatencyMode=true
    IUnknown* lastDevice_ = nullptr;
    // Init() retries before an unknown implementation is treated as native; every Direct3D path
    // publishes its device at creation, so this only ever expires where no such device exists.
    static constexpr uint32_t kDeferredResolutionBudget = 8;
    // How many devices keep their answer. A set rather than one slot: two Direct3D 11 devices
    // presenting at once (two windows, two swapchains, two devices) would otherwise evict each other
    // every frame and re-run the probe - two VirtualQuery calls plus module and path syscalls - on
    // every present the limiter stage hands a device over. Two entries already cover that
    // alternation; four also holds the side devices a game creates, and a lookup is four relaxed
    // loads, so the bound stays this small on purpose.
    static constexpr size_t kProbedDeviceCapacity = 4;
    // Atomic, not mutex-protected: a device-creation thread probes while the presenting thread does,
    // and the presenting path may not take a lock per frame. A lost slot costs one repeated probe.
    std::atomic<IUnknown*> probedDevices_[kProbedDeviceCapacity] = {};
    // Where the next answer goes: the entry a slot gives up is one no hand-over has repeated for a
    // whole cycle of the set.
    std::atomic<size_t> probedDeviceCursor_{0};
    // Init() calls that deferred because no device had reported its implementation yet. Bounded so
    // a process that never hands one over (native Vulkan, Direct3D 9, OpenGL) still gets its
    // interception served instead of deferring forever. Atomic: Init() runs from the presenting
    // path and from the overlay-detection sweep.
    std::atomic<uint32_t> deferredResolutionAttempts_{0};
    PFN_NvAPI_QueryInterface origQueryInterface_ = nullptr;
    PFN_NvAPI_D3D_SetSleepMode origSetSleepMode_ = nullptr;
    PFN_NvAPI_D3D_Sleep origSleep_ = nullptr;
    std::atomic<bool> manualLimiterConfiguredOrActive_{false};
    std::atomic<bool> manualRearmBeforeNextPush_{false};
    // Tri-state: 0 unknown, 1 native, 2 translation wrapper (see Implementation).
    std::atomic<uint8_t> implementationFact_{0};
    // Set when Init() had to defer because no device had reported its implementation yet.
    std::atomic<bool> reflexResolutionDeferred_{false};
    std::atomic<uint32_t> nvapiResolutionAttempts_{0};
    // A filtered QueryInterface hook was wanted before the fact was known, so it is
    // installed the moment a native device names itself.
    std::atomic<bool> queryInterfaceInterceptionRequested_{false};
    std::atomic<uint32_t> targetIntervalUs_{0};
    std::atomic<ULONGLONG> lastNativePacingSignalTick_{0};
    std::atomic<ULONGLONG> lastGameSleepTick_{0};
    std::atomic<bool> gameSleepObserved_{false};
    std::atomic<uint32_t> gameSleepCount_{0};
    std::atomic<DWORD> lastGameSleepThreadId_{0};
    std::atomic<uint32_t> coalescedNestedGameSleepCount_{0};
    std::atomic<uint32_t> unmatchedGameSleepBoundaryCount_{0};
    std::atomic<uint32_t> lastPushedIntervalUs_{UINT32_MAX};
    PFN_NvAPI_D3D_SetSleepMode realSetSleepModeForHook_ = nullptr;  // Real SetSleepMode for detour forwarding
    PFN_NvAPI_D3D_Sleep realSleepForHook_ = nullptr;                // Real Sleep for detour forwarding
    bool directSetSleepModeHooked_ = false;
    bool directSleepHooked_ = false;
    bool directQueryInterfaceHooked_ = false;  // Inline hook on nvapi_QueryInterface (IAT fallback)
    // Non-hook builds keep the same layout but do not install these trampolines.
    [[maybe_unused]] PFN_NvAPI_D3D_SetSleepMode directSetSleepModeTrampoline_ = nullptr;
    [[maybe_unused]] PFN_NvAPI_D3D_Sleep directSleepTrampoline_ = nullptr;
    [[maybe_unused]] PFN_NvAPI_QueryInterface directQueryInterfaceTrampoline_ = nullptr;
    bool loggedMissingDevice_ = false;
    bool loggedMissingSleepDevice_ = false;
    std::atomic<bool> ceOwnedSleepLogged_{false};
    std::atomic<bool> hasLastSleepModeParams_{false};
    NV_SET_SLEEP_MODE_PARAMS lastSleepModeParams_{};
    std::atomic<int64_t> hybridQpcFrequency_{0};
    std::atomic<int64_t> hybridIntervalTicks_{0};
    std::atomic<int64_t> hybridTargetTick_{0};
    static inline thread_local uint32_t s_GameSleepBoundaryDepth_ = 0;
};

// Global instance (forward-declared for static detour methods)
inline ReflexLimiter g_ReflexLimiter;


#include "hook/pacing/reflex_limiter_detail/nvapi_hooks.h"
#include "hook/pacing/reflex_limiter_detail/pacing.h"
inline bool ReflexLimiter::IsSystemModulePath(const char* path) {
    return ce::overlay_compat::detail::ContainsInsensitive(path, "\\system32\\") ||
           ce::overlay_compat::detail::ContainsInsensitive(path, "\\syswow64\\");
}

inline bool ReflexLimiter::IsCaptureHookModulePath(const char* path) {
    return ce::overlay_compat::detail::ContainsInsensitive(path, "capture_hook") ||
           ce::overlay_compat::detail::ContainsInsensitive(path, "d3d12_wrappers") ||
           ce::overlay_compat::detail::ContainsInsensitive(path, "vk_layer_ce_overlay");
}

inline void ReflexLimiter::SetManualLimiterConfiguredOrActive(bool configured) {
    const bool wasConfigured = manualLimiterConfiguredOrActive_.exchange(configured, std::memory_order_acq_rel);
    if (configured && !wasConfigured) {
        EnsureGameOwnedReflexHooks();
    }
}

inline bool ReflexLimiter::IsManualLimiterConfiguredOrActive() const {
    if (manualLimiterConfiguredOrActive_.load(std::memory_order_acquire)) {
        return true;
    }

#ifndef VK_LAYER_CE_OVERLAY
    auto sharedMemoryWantsManualReflex = [](SharedMemoryLayout* shm) {
        if (!shm) {
            return false;
        }
        constexpr uint32_t kNativeMode = static_cast<uint32_t>(LimiterMode::kNative);
        return ce::fps_limiter_policy::IsManualReflexLimiterConfigured(
            shm->fpsLimiter.GetGeneralEnabled(), shm->fpsLimiter.GetGeneralFps(),
            shm->fpsLimiter.GetGeneralLimiterMode(), shm->fpsLimiter.GetCaptureSyncEnabled(),
            shm->fpsLimiter.GetCaptureSyncLimiterMode(), kNativeMode);
    };

    if (sharedMemoryWantsManualReflex(GetHookSharedMemory())) {
        return true;
    }
    if (g_pLocalConfig) {
        const auto& fps = g_pLocalConfig->fpsLimiter;
        return ce::fps_limiter_policy::IsManualReflexLimiterConfigured(
            fps.generalEnabled, fps.generalFps, static_cast<uint32_t>(fps.generalLimiterMode), fps.captureSyncEnabled,
            static_cast<uint32_t>(fps.captureSyncLimiterMode), static_cast<uint32_t>(LimiterMode::kNative));
    }
#endif

    return false;
}

inline void ReflexLimiter::EnsureNvApiQueryInterfaceInterception() {
    // Wanted in this process; served the moment a device names a native implementation.
    // A wrapper forbids it outright (SuppressForTranslationWrapper drops the request).
    if (IsTranslationWrapperSuppressed()) {
        return;
    }
    queryInterfaceInterceptionRequested_.store(true, std::memory_order_release);
    // The consumer that wants this is often the first thing to run after the window in which the
    // layer had nothing to answer with: nvapi64.dll can load before the application creates its
    // Vulkan instance, and Init() is the only other place that asks. Asking here too means a name
    // that arrived since serves the request, instead of leaving it pending for the session. A
    // translation name answers this call by suppressing, and the install below then finds a fact
    // that is no longer native and leaves it alone.
    TryResolveImplementationFromVulkanLayer();
    InstallQueryInterfaceInterceptionIfWanted();
}

inline void ReflexLimiter::EnsureGameOwnedReflexHooks() {
#if REFLEX_IAT_HOOK_AVAILABLE
    // Only a known native implementation may be wrapped; its per-frame callers retry, so an
    // unknown fact needs no pending state here.
    if (GetImplementation() != Implementation::kNative) {
        return;
    }
    if (IsManualLimiterConfiguredOrActive()) {
        RegisterQueryInterfaceHook();
        if (origQueryInterface_ && !directQueryInterfaceHooked_) {
            void* trampoline = nullptr;
            struct QueryInterfacePublication {
                ReflexLimiter* limiter;
                PFN_NvAPI_QueryInterface fallback;
            } publication{this, origQueryInterface_};
            auto publishTrampoline = [](void* published, void* context) {
                if (!context)
                    return;
                auto* state = static_cast<QueryInterfacePublication*>(context);
                auto* limiter = state->limiter;
                limiter->directQueryInterfaceTrampoline_ =
                    reinterpret_cast<PFN_NvAPI_QueryInterface>(published);
                limiter->origQueryInterface_ = published ? limiter->directQueryInterfaceTrampoline_ : state->fallback;
                limiter->directQueryInterfaceHooked_ = published != nullptr;
            };
            if (InlineHook::InstallPublished(reinterpret_cast<void*>(origQueryInterface_),
                                             reinterpret_cast<void*>(&ReflexDetour_QueryInterface), &trampoline,
                                             publishTrampoline, &publication)) {
                HookLogImportant(
                    "ReflexLimiter: Inline hook installed on NvAPI_QueryInterface as IAT fallback "
                    "(trampoline=%p detour=%p orig=%p)",
                    trampoline, &ReflexDetour_QueryInterface, reinterpret_cast<void*>(origQueryInterface_));
            } else {
                static std::atomic<int> s_hookFailLog{0};
                if (s_hookFailLog.fetch_add(1, std::memory_order_relaxed) < 3) {
                    HookLogImportant("ReflexLimiter: Failed to install inline hook on NvAPI_QueryInterface");
                }
            }
        }
        EnsureNvAPIHooksInstalled();
    }
#endif
}

#if REFLEX_IAT_HOOK_AVAILABLE

inline void ReflexLimiter::RegisterQueryInterfaceHook() {
    static std::atomic<bool> s_dynamicHookRegistered{false};
    if (!s_dynamicHookRegistered.exchange(true, std::memory_order_acq_rel)) {
        IATHook::RegisterDynamicHook("nvapi_QueryInterface", reinterpret_cast<void*>(&ReflexDetour_QueryInterface),
                                     reinterpret_cast<void**>(&origQueryInterface_));
        IATHook::InitializeGetProcAddressHook();
        HookLogImportant("ReflexLimiter: Registered filtered nvapi_QueryInterface GetProcAddress hook");
    }

    HMODULE hNvApi64 = GetModuleHandleW(L"nvapi64.dll");
    if (hNvApi64 && !origQueryInterface_) {
        origQueryInterface_ =
            reinterpret_cast<PFN_NvAPI_QueryInterface>(GetProcAddress(hNvApi64, "nvapi_QueryInterface"));
    }

    static std::atomic<bool> s_iatPatchAttempted{false};
    const bool anyNvApiLoaded = hNvApi64 || GetModuleHandleW(L"nvapi.dll");
    if (anyNvApiLoaded && !s_iatPatchAttempted.exchange(true, std::memory_order_acq_rel)) {
        void* original = nullptr;
        const bool patched64 = IATHook::PatchIATAllModules(
            "nvapi64.dll", "nvapi_QueryInterface", reinterpret_cast<void*>(&ReflexDetour_QueryInterface), &original);
        if (original && !origQueryInterface_) {
            origQueryInterface_ = reinterpret_cast<PFN_NvAPI_QueryInterface>(original);
        }
        original = nullptr;
        const bool patched32 = IATHook::PatchIATAllModules(
            "nvapi.dll", "nvapi_QueryInterface", reinterpret_cast<void*>(&ReflexDetour_QueryInterface), &original);
        if (original && !origQueryInterface_) {
            origQueryInterface_ = reinterpret_cast<PFN_NvAPI_QueryInterface>(original);
        }
        HookLogImportant("ReflexLimiter: Filtered nvapi_QueryInterface IAT hook attempted (nvapi64=%d nvapi=%d)",
                         patched64 ? 1 : 0, patched32 ? 1 : 0);
    }
}

inline bool ReflexLimiter::ShouldReturnWrapperToCaller(const void* callerAddress, char* callerPath,
                                                       size_t callerPathLen, const char** reasonOut) const {
    if (callerPath && callerPathLen > 0) {
        callerPath[0] = '\0';
    }
    if (reasonOut) {
        *reasonOut = "unknown";
    }

    const bool haveCallerPath =
        ce::overlay_compat::TryGetModulePathFromCodeAddress(callerAddress, callerPath, callerPathLen);
    const bool callerIsStreamlineRuntime =
        haveCallerPath && (ce::overlay_compat::IsStreamlineFrameGenerationModulePath(callerPath) ||
                           ce::overlay_compat::IsFFXFrameGenerationModulePath(callerPath));
    const bool callerIsThirdPartyOverlay =
        haveCallerPath && ce::overlay_compat::IsThirdPartyOverlayModulePath(callerPath);
    const bool callerIsSystemModule = !haveCallerPath || IsSystemModulePath(callerPath);
    const bool callerIsCaptureHookModule = haveCallerPath && IsCaptureHookModulePath(callerPath);
    const bool manualReflex = IsManualLimiterConfiguredOrActive();
    const bool shouldReturnWrapper = ce::fps_limiter_policy::ShouldReturnNvApiReflexWrapper(
        manualReflex, callerIsStreamlineRuntime, callerIsThirdPartyOverlay, callerIsSystemModule,
        callerIsCaptureHookModule);

    if (reasonOut) {
        if (!manualReflex) {
            *reasonOut = "manual_reflex_off";
        } else if (callerIsStreamlineRuntime) {
            *reasonOut = "streamline_or_fg_runtime";
        } else if (callerIsThirdPartyOverlay) {
            *reasonOut = "third_party_overlay";
        } else if (callerIsSystemModule) {
            *reasonOut = haveCallerPath ? "system_module" : "unknown_caller";
        } else if (callerIsCaptureHookModule) {
            *reasonOut = "capture_hook_module";
        } else {
            *reasonOut = "game_caller";
        }
    }

    return shouldReturnWrapper;
}

inline void* __cdecl ReflexLimiter::ReflexDetour_QueryInterface(uint32_t functionId) {
    auto& limiter = g_ReflexLimiter;
    auto queryInterface = limiter.origQueryInterface_;
    if (!queryInterface || queryInterface == &ReflexDetour_QueryInterface) {
        return nullptr;
    }
    if (HookIsShuttingDown())
        return queryInterface(functionId);

    static thread_local bool s_insideQueryInterface = false;
    if (s_insideQueryInterface) {
        return queryInterface(functionId);
    }

    s_insideQueryInterface = true;
    void* result = queryInterface(functionId);
    s_insideQueryInterface = false;

    // This detour is the process-wide nvapi_QueryInterface resolution point, so
    // the DLSS driver-settings overrides plug in here rather than installing a
    // second hook on the same export. They only claim the DRS getter resolved
    // by a DLSS frame generation consumer, and only while at least one of
    // `dlss_fg_preset` / `dlss_fg_mode` / the multi-frame keys is configured.
    if (void* dlssDrsWrapper = ce::ngx_drs::MaybeWrapQueryInterface(functionId, result,
                                                                    __builtin_return_address(0))) {
        return dlssDrsWrapper;
    }
    // Flip metering a translation NVAPI lacks, carried to the Vulkan layer for a D3D12-on-Vulkan device.
    if (void* flipMetering = ce::flip_metering_bridge::MaybeAnswerQueryInterface(functionId, result,
                                                                                __builtin_return_address(0))) {
        return flipMetering;
    }

    if (functionId != NVAPI_ID_D3D_SetSleepMode && functionId != NVAPI_ID_D3D_Sleep) {
        return result;
    }

    if (functionId == NVAPI_ID_D3D_SetSleepMode && result && !limiter.origSetSleepMode_) {
        limiter.origSetSleepMode_ = reinterpret_cast<PFN_NvAPI_D3D_SetSleepMode>(result);
        limiter.realSetSleepModeForHook_ = limiter.origSetSleepMode_;
    } else if (functionId == NVAPI_ID_D3D_Sleep && result && !limiter.origSleep_) {
        limiter.origSleep_ = reinterpret_cast<PFN_NvAPI_D3D_Sleep>(result);
        limiter.realSleepForHook_ = limiter.origSleep_;
    }
    if (limiter.origSetSleepMode_ && limiter.origSleep_ && !limiter.available_.load(std::memory_order_acquire)) {
        limiter.available_.store(true, std::memory_order_release);
        HookLogImportant("ReflexLimiter: Ready through filtered nvapi_QueryInterface hook (SetSleepMode=%p, Sleep=%p)",
                         (void*)limiter.origSetSleepMode_, (void*)limiter.origSleep_);
    }
    if (!result) {
        return nullptr;
    }

    char callerPath[MAX_PATH] = {};
    const char* reason = nullptr;
    const void* callerAddress = __builtin_return_address(0);
    const bool returnWrapper =
        limiter.ShouldReturnWrapperToCaller(callerAddress, callerPath, sizeof(callerPath), &reason);

    if (returnWrapper) {
        static std::atomic<int> s_wrapperLogCount{0};
        const int logCount = s_wrapperLogCount.fetch_add(1, std::memory_order_relaxed);
        if (logCount < 12) {
            HookLogImportant("ReflexLimiter: Returning %s wrapper from nvapi_QueryInterface to %s",
                             functionId == NVAPI_ID_D3D_SetSleepMode ? "SetSleepMode" : "Sleep",
                             callerPath[0] ? callerPath : "unknown");
        }
        return functionId == NVAPI_ID_D3D_SetSleepMode ? reinterpret_cast<void*>(&ReflexDetour_SetSleepMode)
                                                       : reinterpret_cast<void*>(&ReflexDetour_Sleep);
    }

    if (limiter.IsManualLimiterConfiguredOrActive()) {
        static std::atomic<int> s_passthroughLogCount{0};
        const int logCount = s_passthroughLogCount.fetch_add(1, std::memory_order_relaxed);
        if (logCount < 12) {
            HookLogImportant("ReflexLimiter: Passing through %s nvapi_QueryInterface caller (%s, %s)",
                             functionId == NVAPI_ID_D3D_SetSleepMode ? "SetSleepMode" : "Sleep",
                             reason ? reason : "unknown", callerPath[0] ? callerPath : "unknown");
        }
    }

    return result;
}

#endif  // REFLEX_IAT_HOOK_AVAILABLE


// ============================================================================
// Static detour method definitions (after g_ReflexLimiter declaration)
// Only compiled in the Hook DLL build context.
// ============================================================================

#if REFLEX_IAT_HOOK_AVAILABLE

inline NvAPI_Status __cdecl ReflexLimiter::ReflexDetour_SetSleepMode(IUnknown* pDev,
                                                                     NV_SET_SLEEP_MODE_PARAMS* pParams) {
    auto& limiter = g_ReflexLimiter;

    auto forwardSetSleepMode = limiter.GetForwardSetSleepMode();
    if (!forwardSetSleepMode) {
        return NVAPI_ERROR;
    }
    if (HookIsShuttingDown())
        return forwardSetSleepMode(pDev, pParams);

    static thread_local bool s_InsideReflexSetSleepMode = false;
    if (s_InsideReflexSetSleepMode) {
        return forwardSetSleepMode(pDev, pParams);
    }

    s_InsideReflexSetSleepMode = true;
    NvAPI_Status status = limiter.InterceptSetSleepMode(pDev, pParams);
    s_InsideReflexSetSleepMode = false;

    // Reuse the shared interception path so the inline NvAPI detour also applies
    // our minimumIntervalUs override instead of only observing activation.
    return status;
}

inline NvAPI_Status __cdecl ReflexLimiter::ReflexDetour_Sleep(IUnknown* pDev) {
    auto& limiter = g_ReflexLimiter;

    auto forwardSleep = limiter.GetForwardSleep();
    if (!forwardSleep) {
        return NVAPI_ERROR;
    }
    if (HookIsShuttingDown())
        return forwardSleep(pDev);

    if (pDev && limiter.lastDevice_ != pDev) {
        limiter.lastPushedIntervalUs_.store(UINT32_MAX, std::memory_order_release);
    }
    limiter.lastDevice_ = pDev;

    static std::atomic<int> s_sleepInterceptLog{0};
    const int interceptLogCount = s_sleepInterceptLog.fetch_add(1, std::memory_order_relaxed);
    if (interceptLogCount < 10) {
        HookLogImportant(
            "ReflexLimiter: Sleep intercepted via inline hook (device=%p, forward=%p, directHooked=%d, "
            "sleepCount=%u, gameActivated=%d)",
            pDev, forwardSleep, limiter.directSleepHooked_ ? 1 : 0, limiter.GetGameSleepCount(),
            limiter.IsGameActivated() ? 1 : 0);
    }

    const bool ownsSleepBoundary = limiter.BeginGameSleepBoundary("NvAPI");

    NvAPI_Status status = forwardSleep(pDev);
    limiter.EndGameSleepBoundary(ownsSleepBoundary, status == NVAPI_OK, "NvAPI");
    if (status != NVAPI_OK) {
        static std::atomic<int> s_sleepFailLogCount{0};
        const int failCount = s_sleepFailLogCount.fetch_add(1, std::memory_order_relaxed);
        if (failCount < 5) {
            HookLogImportant("ReflexLimiter: NvAPI Sleep forward failed (status=%d)", status);
        }
    }
    return status;
}

#endif  // REFLEX_IAT_HOOK_AVAILABLE
