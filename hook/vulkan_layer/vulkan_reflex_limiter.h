#pragma once

#include "vulkan_layer.h"

#include "hook/pacing/fps_limiter.h"
#include "hook/metrics/perf_logger.h"
#include "hook/metrics/system_latency_frame_begin.h"
#include "hook/metrics/system_latency_metrics.h"
#include "layer_main.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>

#include "hook/pacing/reflex_limiter_detail/translation_wrapper.h"
#include "hook/pacing/reflex_limiter_detail/vulkan_layer_engine_name.h"

// Where the fact crosses the DLL boundary. ReflexLimiter is one inline object per module
// (reflex_limiter.h), and the engine name is read here, in the layer, while the consumers the fact
// serves - the nvapi_QueryInterface interception ArmNgxDrsOverridesIfConfigured requests - run in
// the hook DLL. A process that presents on Vulkan hands that DLL no Direct3D device, so without this
// hand-over its ReflexLimiter::Init() defers until its budget runs out. Two one-way edges, no
// polling:
//
//   * the name is stored here and exported as CEVulkanLayerApplicationEngineName (declared in
//     layer_wsi_surface_bridge.h and defined with the other bridge exports); the hook DLL pulls it
//     through reflex_limiter_detail/vulkan_layer_engine_name.h when it arrives after the instance;
//   * it is pushed into a resident hook DLL's CEHookNoteVulkanApplicationEngineName right after
//     storing, which is the usual order - the hook is in the process before the game creates its
//     instance.
//
// Written under a mutex because two instances can be created concurrently, and read from another
// module through the export, so the stored name has to be complete whenever it is visible.
namespace ce::vulkan_layer_engine_name {

inline std::mutex g_applicationEngineNameMutex;
inline char g_applicationEngineName[kMaxApplicationEngineNameBytes] = {};
inline bool g_applicationEngineNameKnown = false;

using HookNoteApplicationEngineNameFn = void (*)(const char*);

// The name this instance was created with. Not latched to the first instance as such: two instances
// cannot be ordered, so the latest name answers. One direction is latched, though - a translation
// layer's name is kept once it has been stored. It is the direction that forbids work, and the hook
// DLL that pulls this name has not necessarily latched it yet: a process that created DXVK's
// instance first and let a later, differently named instance overwrite the answer would hand the
// pull a native name and let it install the nvapi_QueryInterface patch this gate exists to prevent,
// which no later "DXVK" can take back.
inline bool StoreApplicationEngineName(const char* engineName) {
    if (!engineName || !engineName[0]) {
        return false;
    }
    // Vulkan requires pEngineName to be NUL-terminated; a name of this length or longer is not one
    // this can answer with, and a cut-off "vkd3d" would be the wrong answer rather than none.
    const size_t length = strnlen(engineName, kMaxApplicationEngineNameBytes);
    if (length == 0 || length >= kMaxApplicationEngineNameBytes) {
        return false;
    }
    std::lock_guard<std::mutex> lock(g_applicationEngineNameMutex);
    if (g_applicationEngineNameKnown &&
        ce::reflex_translation_wrapper::IsD3DToVulkanTranslationEngine(g_applicationEngineName)) {
        // Keep the answer that forbids work; see this function's comment.
        return false;
    }
    memcpy(g_applicationEngineName, engineName, length);
    g_applicationEngineName[length] = '\0';
    g_applicationEngineNameKnown = true;
    return true;
}

// TRUE and the complete NUL-terminated name, FALSE while no instance has named an engine and when
// `buffer` cannot hold the whole name: the getter never truncates, so a caller that offers less than
// the layer stored gets no answer instead of a name that reads as a different engine.
inline BOOL ReadApplicationEngineName(char* buffer, uint32_t capacity) {
    if (!buffer || capacity == 0) {
        return FALSE;
    }
    buffer[0] = '\0';
    std::lock_guard<std::mutex> lock(g_applicationEngineNameMutex);
    if (!g_applicationEngineNameKnown) {
        return FALSE;
    }
    const size_t length = strnlen(g_applicationEngineName, kMaxApplicationEngineNameBytes);
    if (length + 1 > capacity) {
        return FALSE;
    }
    memcpy(buffer, g_applicationEngineName, length + 1);
    return TRUE;
}

#ifdef CE_UNIT_TESTS
// The store is process-lifetime by design, so a suite that proves one direction after the other
// needs one seam that reopens it. Never reachable in a product build.
inline void TestResetApplicationEngineNameForUnitTest() {
    std::lock_guard<std::mutex> lock(g_applicationEngineNameMutex);
    g_applicationEngineName[0] = '\0';
    g_applicationEngineNameKnown = false;
}
#endif

// The push edge, for the hook DLL that is already resident. Resolved per instance and never cached:
// the hook is injected at the process's own time, and a cached miss would silence the hand-over for
// the rest of the process. Module handle only, never a load - the hook DLL is either in this process
// or the name waits for its pull.
inline void PushApplicationEngineNameToHookDll(const char* engineName) {
    HMODULE hook = GetModuleHandleW(L"capture_hook_x64.dll");
    if (!hook) {
        hook = GetModuleHandleW(L"capture_hook_x86.dll");
    }
    if (!hook) {
        static std::atomic<bool> s_loggedAbsent{false};
        if (!s_loggedAbsent.exchange(true, std::memory_order_acq_rel)) {
            LayerLog("Vulkan engine name bridge: no capture hook DLL resident yet; a hook that arrives later "
                     "pulls the name through CEVulkanLayerApplicationEngineName");
        }
        return;
    }
    const auto note = reinterpret_cast<HookNoteApplicationEngineNameFn>(
        GetProcAddress(hook, "CEHookNoteVulkanApplicationEngineName"));
    if (!note) {
        static std::atomic<bool> s_loggedMissingExport{false};
        if (!s_loggedMissingExport.exchange(true, std::memory_order_acq_rel)) {
            LayerLog("Vulkan engine name bridge: resident hook DLL exports no "
                     "CEHookNoteVulkanApplicationEngineName");
        }
        return;
    }
    note(engineName);
    static std::atomic<bool> s_loggedPushed{false};
    if (!s_loggedPushed.exchange(true, std::memory_order_acq_rel)) {
        LayerLog("Vulkan engine name bridge: pushed the instance engine name to the hook DLL (%.64s)",
                 engineName);
    }
}

}  // namespace ce::vulkan_layer_engine_name

// The layer's own evidence for the fact ReflexLimiter gates on: the engine name an
// application put into VkApplicationInfo, which the layer already reads at vkCreateInstance
// (vulkan_layer_hooks.cpp, for the D3D12 flip-metering bridge as well). A D3D->Vulkan
// translation layer presents another API's frames there - DXVK for D3D11, vkd3d for D3D12 -
// so the process owns no Direct3D low-latency path of its own and CE's Direct3D pacing is
// suppressed; a native Vulkan game names its own engine and keeps every native path. The D3D
// path derives the same kind of fact from the device it is handed (hook DLL), never from a
// module the process maps. What the fact means to this layer's own limiter is narrower and is
// stated with that class below: the application's VK_NV_low_latency2 path is real under a
// translation name and keeps pacing, only CE's own NvAPI Vulkan state is shut.
//
// It has to answer the fact, not only suppress. ReflexLimiter::Init() defers while the fact is
// unknown, and in this DLL the deferral is not reserved to Direct3D callers: the layer compiles
// FpsLimiter and its own present path calls g_ReflexLimiter.Init()
// (hook/pacing/fps_limiter_detail/apply.h), so this module spends the same budget a Direct3D
// process does, and the name is what it answers with - ahead of the budget, which after
// kDeferredResolutionBudget rounds resolves the other way as native
// (reflex_limiter_detail/nvapi_hooks.h, NoteNativeImplementation "no device hand-over"). The name
// is read at vkCreateInstance, i.e. before this layer's first present, so it always answers first.
// The nvapi_QueryInterface interception this fact serves is not installed here: under
// VK_LAYER_CE_OVERLAY, REFLEX_IAT_HOOK_AVAILABLE is 0 and this DLL has no interception to serve.
// It is the hook DLL's, and that DLL receives this same name through
// reflex_limiter_detail/vulkan_layer_engine_name.h. An absent or empty name is no answer.
//
// This module's own ReflexLimiter is the copy nothing above reads, so the name is handed over as
// well (ce::vulkan_layer_engine_name above): stored for the hook DLL's pull, and pushed into that
// module when it is already resident.
inline void NoteApplicationEngineNameForNativeLowLatency(const char* engineName) {
    g_ReflexLimiter.NoteVulkanInstanceEngineName(engineName);
    if (ce::vulkan_layer_engine_name::StoreApplicationEngineName(engineName)) {
        // Only the forbidding direction is pushed. A native name must be *pulled*, because at
        // vkCreateInstance this process may still load a replacement d3d11.dll - a Direct3D game on
        // DXVK can create an instance of its own before DXVK creates the one that names itself - and
        // the permitting answer is the one that installs an IAT patch nobody can take back.
        if (ce::reflex_translation_wrapper::IsD3DToVulkanTranslationEngine(engineName)) {
            ce::vulkan_layer_engine_name::PushApplicationEngineNameToHookDll(engineName);
        }
    }
}

// Vulkan-native Reflex pacing through NVIDIA's public Vulkan low-latency
// NvAPI contract. This path works with a VkDevice created by the game and does
// not reinterpret it as the IUnknown required by NvAPI_D3D_SetSleepMode.
//
// The fact it honours stays with ReflexLimiter (see SuppressForTranslationWrapper), which the
// layer establishes from the instance engine name above. It covers one of the two states here:
//
//   * CE's own NvAPI Vulkan state - PrepareLocked, setSleepMode_, getSleepStatus_, sleep_, the
//     kInitId/kSetSleepModeId path. Initialising it in a D3D11 game that DXVK presents on Vulkan
//     creates a context nothing in that process consumes, so it stays shut under the fact.
//   * the game's own VK_NV_low_latency2 state, which this layer only observes and retargets
//     (IsModernGameSleepRecentLocked). dxvk-nvapi translates the game's own
//     NvAPI_D3D_SetSleepMode/NvAPI_D3D_Sleep into vkSetLatencySleepModeNV/vkLatencySleepNV on
//     the application's VkDevice, and those calls pass through this layer, so that consumer is
//     real under a dxvk or vkd3d engine name too and CE's frame limiter paces through it instead
//     of falling back to its timer. A native Vulkan game reaches both states.
class VulkanReflexLimiter {
public:
    void SetDevice(VkDevice device, DeviceDispatch* dispatch) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (device != device_) {
            DestroyLocked();
            device_ = device;
            dispatch_ = dispatch;
            nextInitAttemptTick_ = 0;
            nextGameStatusAttemptTick_ = 0;
        } else {
            dispatch_ = dispatch;
        }
    }

    bool IsAvailable() {
        std::lock_guard<std::mutex> lock(mutex_);
        // The application's own low-latency consumer outranks the fact: dxvk-nvapi drives
        // VK_NV_low_latency2 on this device whatever the engine name says.
        if (IsModernGameSleepRecentLocked()) {
            return true;
        }
        if (OwnNvApiVulkanStateBlocked()) {
            return false;
        }
        PrepareLocked();
        return legacyGameOwned_ ||
               (initialized_ && semaphore_ != VK_NULL_HANDLE && dispatch_ && dispatch_->fp_vkWaitSemaphores);
    }

    bool IsGameActive() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (IsModernGameSleepRecentLocked()) {
            return true;
        }
        // The legacy context below is detected through NvAPI's Vulkan GetSleepStatus, i.e. it is
        // CE's own state and therefore gated.
        if (OwnNvApiVulkanStateBlocked()) {
            return false;
        }
        if (legacyGameOwned_) {
            return true;
        }
        if (initialized_ || device_ == VK_NULL_HANDLE || !dispatch_) {
            return false;
        }
        ResolveFunctionsLocked();
        if (!getSleepStatus_ || !setSleepMode_) {
            return false;
        }
        const uint64_t now = GetTickCount64();
        if (now < nextGameStatusAttemptTick_) {
            return false;
        }
        nextGameStatusAttemptTick_ = now + 250;
        return DetectLegacyGameContextLocked();
    }

    bool SetTargetFps(int fps) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (IsModernGameSleepRecentLocked() && modernSwapchain_ != VK_NULL_HANDLE && dispatch_ &&
            dispatch_->fp_vkSetLatencySleepModeNV && fps > 0) {
            const uint32_t intervalUs = TargetIntervalUs(fps);
            if (modernConfiguredIntervalUs_ != intervalUs) {
                VkLatencySleepModeInfoNV params = modernGameSleepMode_;
                params.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV;
                params.lowLatencyMode = VK_TRUE;
                params.minimumIntervalUs = intervalUs;
                const VkResult result =
                    dispatch_->fp_vkSetLatencySleepModeNV(device_, modernSwapchain_, &params);
                if (result != VK_SUCCESS) {
                    LayerLog("Vulkan Reflex: VK_NV_low_latency2 target push failed result=%d target=%d",
                             static_cast<int>(result), fps);
                    return false;
                }
                modernConfiguredIntervalUs_ = intervalUs;
                LayerLog("Vulkan Reflex: game-owned VK_NV_low_latency2 pacing target=%d intervalUs=%u", fps,
                         intervalUs);
            }
            return true;
        }
        // Everything below paces through NvAPI's Vulkan entry points on state CE creates, so a
        // translated process stops at the game-owned branch above.
        if (OwnNvApiVulkanStateBlocked()) {
            return false;
        }
        PrepareLocked();
        if ((!initialized_ && !legacyGameOwned_) || !setSleepMode_ || fps <= 0) {
            return false;
        }
        const uint32_t intervalUs = TargetIntervalUs(fps);
        if (configuredIntervalUs_ == intervalUs) {
            return true;
        }

        NvVulkanSetSleepModeParams params{};
        params.version = MakeVersion(sizeof(params), 1);
        params.lowLatencyMode = 1;
        params.lowLatencyBoost = 0;
        params.minimumIntervalUs = intervalUs;
        const int status = setSleepMode_(AsHandle(device_), &params);
        if (status != kNvApiOk) {
            LayerLog("Vulkan Reflex: NvAPI_Vulkan_SetSleepMode failed status=%d target=%d", status, fps);
            FailLocked();
            return false;
        }
        configuredIntervalUs_ = intervalUs;
        LayerLog("Vulkan Reflex: driver pacing configured target=%d intervalUs=%u", fps, intervalUs);
        return true;
    }

    bool Sleep(int64_t* waitUs) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (waitUs) {
            *waitUs = 0;
        }
        // The application has already called vkLatencySleepNV at the optimal
        // pre-input point and waited on its semaphore. Do not issue a second
        // sleep; our job is only to keep its persistent interval overridden.
        if (IsModernGameSleepRecentLocked() && modernConfiguredIntervalUs_ != 0) {
            return true;
        }
        // The sleeps below wait on a semaphore only CE's own NvAPI Vulkan state owns.
        if (OwnNvApiVulkanStateBlocked()) {
            return false;
        }
        // Another component already initialized the legacy Vulkan Reflex
        // device. Its own per-frame Sleep remains the owner; SetSleepMode still
        // gives the driver a persistent native cap without CE duplicating or
        // destroying that component's semaphore context.
        if (legacyGameOwned_ && configuredIntervalUs_ != 0) {
            return true;
        }
        if (!initialized_ || configuredIntervalUs_ == 0 || !sleep_ || semaphore_ == VK_NULL_HANDLE || !dispatch_ ||
            !dispatch_->fp_vkWaitSemaphores) {
            return false;
        }

        LARGE_INTEGER frequency{};
        LARGE_INTEGER start{};
        LARGE_INTEGER end{};
        QueryPerformanceFrequency(&frequency);
        QueryPerformanceCounter(&start);

        const uint64_t signalValue = ++signalValue_;
        const int sleepStatus = sleep_(AsHandle(device_), signalValue);
        VkResult waitResult = VK_ERROR_INITIALIZATION_FAILED;
        if (sleepStatus == kNvApiOk) {
            VkSemaphoreWaitInfo waitInfo = {};
            waitInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
            waitInfo.semaphoreCount = 1;
            waitInfo.pSemaphores = &semaphore_;
            waitInfo.pValues = &signalValue;
            waitResult = dispatch_->fp_vkWaitSemaphores(device_, &waitInfo, UINT64_MAX);
        }

        QueryPerformanceCounter(&end);
        if (waitUs && frequency.QuadPart > 0) {
            *waitUs = (end.QuadPart - start.QuadPart) * 1000000 / frequency.QuadPart;
        }
        if (sleepStatus != kNvApiOk || waitResult != VK_SUCCESS) {
            LayerLog("Vulkan Reflex: native sleep failed nvapi=%d vulkan=%d signal=%llu", sleepStatus,
                     static_cast<int>(waitResult), static_cast<unsigned long long>(signalValue));
            FailLocked();
            return false;
        }
        return true;
    }

    bool QueryLatencyReport(VkDevice device, ce::system_latency::NativeReport& report);

    void Clear() {
        std::lock_guard<std::mutex> lock(mutex_);
        // Both halves belong here: the game's own interval is restored, and the own state is only
        // cleared where CE may have created it (see ClearLocked).
        ClearLocked();
    }

    void ShutdownDevice(VkDevice device) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (device == device_) {
            // This runs from Capture_vkDestroyDevice, and destroying a device frees its children
            // whether or not the application destroyed its swapchain first. The record goes before
            // DestroyLocked, so the restore inside it never addresses a handle that belongs to the
            // device being destroyed.
            ForgetModernSwapchainLocked(device, modernSwapchain_);
            DestroyLocked();
            device_ = VK_NULL_HANDLE;
            dispatch_ = nullptr;
        }
    }

    // The other half of the swapchain teardown: Capture_vkDestroySwapchainKHR retires the layer's
    // own per-swapchain state around its down-call, and the game-owned low-latency record this
    // limiter keeps belongs to that same handle. It is dropped here, before the driver frees the
    // swapchain, because Clear()/DestroyLocked() restore the application's mode *through* that
    // VkSwapchainKHR - passing a destroyed one is invalid usage, and after a destroy this limiter
    // has no live handle to restore.
    void ForgetSwapchain(VkDevice device, VkSwapchainKHR swapchain) {
        std::lock_guard<std::mutex> lock(mutex_);
        ForgetModernSwapchainLocked(device, swapchain);
    }

    VkResult InterceptSetSleepMode(VkDevice device, VkSwapchainKHR swapchain,
                                   const VkLatencySleepModeInfoNV* params,
                                   PFN_vkSetLatencySleepModeNV original) {
        if (!original) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        if (device != device_) {
            return original(device, swapchain, params);
        }
        // Deliberately not gated: this is the application's own VK_NV_low_latency2 mode, which
        // CE only records and retargets, and it is the path a translated process paces through.
        modernSwapchain_ = swapchain;
        if (params) {
            modernGameSleepMode_ = *params;
            modernGameSleepMode_.pNext = nullptr;
        }
        VkLatencySleepModeInfoNV overridden{};
        const VkLatencySleepModeInfoNV* forwarded = params;
        if (params && modernConfiguredIntervalUs_ != 0) {
            overridden = *params;
            overridden.lowLatencyMode = VK_TRUE;
            overridden.minimumIntervalUs = modernConfiguredIntervalUs_;
            forwarded = &overridden;
        }
        if (!modernSetObserved_) {
            modernSetObserved_ = true;
            LayerLog("Vulkan Reflex: observed game VK_NV_low_latency2 sleep mode lowLatency=%u boost=%u interval=%u",
                     params ? params->lowLatencyMode : 0, params ? params->lowLatencyBoost : 0,
                     params ? params->minimumIntervalUs : 0);
        }
        return original(device, swapchain, forwarded);
    }

    VkResult InterceptSleep(VkDevice device, VkSwapchainKHR swapchain, const VkLatencySleepInfoNV* params,
                            PFN_vkLatencySleepNV original) {
        if (!original) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        const VkResult result = original(device, swapchain, params);
        if (result == VK_SUCCESS) {
            // The game samples input right after this wait returns; see
            // system_latency_frame_begin.h. Recorded before taking the lock so
            // the anchor is not skewed by contention with the telemetry read.
            ce::system_latency::NoteFrameBegin(PerfLogger::GetQpcUs(),
                                               ce::system_latency::FrameBeginKind::LowLatencySleepReturn,
                                               GetCurrentThreadId());
            std::lock_guard<std::mutex> lock(mutex_);
            if (device == device_) {
                modernSwapchain_ = swapchain;
                modernLastGameSleepTick_ = GetTickCount64();
                if (!modernSleepObserved_) {
                    modernSleepObserved_ = true;
                    LayerLog("Vulkan Reflex: observed game vkLatencySleepNV; using game-owned pre-input pacing");
                }
            }
        }
        return result;
    }

public:
    // The Vulkan NvAPI ABI this state owns, and the entry points it resolves from nvapi64.dll. The
    // shapes and the install seam below are public so a unit test can record calls into them; no
    // code outside this header resolves or calls them any other way.
    struct NvVulkanSetSleepModeParams {
        uint32_t version;
        uint8_t lowLatencyMode;
        uint8_t lowLatencyBoost;
        uint32_t minimumIntervalUs;
        uint8_t reserved[32];
    };
    static_assert(sizeof(NvVulkanSetSleepModeParams) == 44, "NvAPI Vulkan sleep-mode ABI changed");

    struct NvVulkanGetSleepStatusParams {
        uint32_t version;
        uint8_t lowLatencyMode;
        uint8_t reserved[128];
    };
    static_assert(sizeof(NvVulkanGetSleepStatusParams) == 136, "NvAPI Vulkan sleep-status ABI changed");

    using NvApiQueryInterface = void*(__cdecl*)(uint32_t id);
    using NvApiVulkanInit = int(__cdecl*)(HANDLE device, HANDLE* semaphore);
    using NvApiVulkanDestroy = int(__cdecl*)(HANDLE device);
    using NvApiVulkanGetSleepStatus = int(__cdecl*)(HANDLE device, NvVulkanGetSleepStatusParams* params);
    using NvApiVulkanSetSleepMode = int(__cdecl*)(HANDLE device, NvVulkanSetSleepModeParams* params);
    using NvApiVulkanSleep = int(__cdecl*)(HANDLE device, uint64_t signalValue);

    // The seam the own-state gate can be observed through: a test process has no device to hand the
    // driver, so the entry points are recorded instead. All four go in together because
    // ResolveFunctionsLocked treats a complete set as resolved, which is what keeps the system's real
    // nvapi64.dll out of a test; getSleepStatus_ is left null so legacy-context detection - another
    // NvAPI Vulkan call - stays out of it as well. Compiled only into the test build, as every other
    // install seam in the pacing code is.
#ifdef CE_UNIT_TESTS
    void TestInstallNvApiVulkanEntryPointsForUnitTest(NvApiVulkanInit init, NvApiVulkanDestroy destroy,
                                                      NvApiVulkanSetSleepMode setSleepMode,
                                                      NvApiVulkanSleep sleep) {
        std::lock_guard<std::mutex> lock(mutex_);
        init_ = init;
        destroy_ = destroy;
        setSleepMode_ = setSleepMode;
        sleep_ = sleep;
        getSleepStatus_ = nullptr;
        loggedIncomplete_ = false;
    }
#endif

private:
    static constexpr int kNvApiOk = 0;
    static constexpr uint32_t kInitId = 0x5c1696b6;
    static constexpr uint32_t kDestroyId = 0x11a5932b;
    static constexpr uint32_t kGetSleepStatusId = 0xadf966af;
    static constexpr uint32_t kSetSleepModeId = 0x2acfd162;
    static constexpr uint32_t kSleepId = 0x36732b1e;

    static uint32_t MakeVersion(size_t size, uint32_t version) {
        return static_cast<uint32_t>(size) | (version << 16);
    }

    static uint32_t TargetIntervalUs(int fps) {
        return static_cast<uint32_t>((1000000ULL + static_cast<uint32_t>(fps) / 2) /
                                     static_cast<uint32_t>(fps));
    }

    // ReflexLimiter holds the translation-wrapper fact this DLL established for itself; this
    // limiter only reads it. It settles one question, never "may this device be paced": CE's own
    // NvAPI Vulkan state has no consumer in a translated process, while the application's own
    // VK_NV_low_latency2 consumer does exist and keeps pacing (see the class comment).
    static bool OwnNvApiVulkanStateBlocked() {
        return g_ReflexLimiter.IsTranslationWrapperSuppressed();
    }

    bool IsModernGameSleepRecentLocked() const {
        if (!modernSleepObserved_ || modernLastGameSleepTick_ == 0 || modernSwapchain_ == VK_NULL_HANDLE ||
            !dispatch_ || !dispatch_->fp_vkSetLatencySleepModeNV) {
            return false;
        }
        const uint64_t now = GetTickCount64();
        return now >= modernLastGameSleepTick_ && now - modernLastGameSleepTick_ <= 500;
    }

    static HANDLE AsHandle(VkDevice device) {
        return reinterpret_cast<HANDLE>(device);
    }

    void ResolveFunctionsLocked() {
        if (init_ && destroy_ && setSleepMode_ && sleep_) {
            return;
        }
#ifdef _WIN64
        HMODULE nvapi = GetModuleHandleW(L"nvapi64.dll");
#else
        HMODULE nvapi = GetModuleHandleW(L"nvapi.dll");
#endif
        if (!nvapi) {
            return;
        }
        auto query = reinterpret_cast<NvApiQueryInterface>(GetProcAddress(nvapi, "nvapi_QueryInterface"));
        if (!query) {
            return;
        }
        init_ = reinterpret_cast<NvApiVulkanInit>(query(kInitId));
        destroy_ = reinterpret_cast<NvApiVulkanDestroy>(query(kDestroyId));
        getSleepStatus_ = reinterpret_cast<NvApiVulkanGetSleepStatus>(query(kGetSleepStatusId));
        setSleepMode_ = reinterpret_cast<NvApiVulkanSetSleepMode>(query(kSetSleepModeId));
        sleep_ = reinterpret_cast<NvApiVulkanSleep>(query(kSleepId));
        if ((!init_ || !destroy_ || !setSleepMode_ || !sleep_) && !loggedIncomplete_) {
            loggedIncomplete_ = true;
            LayerLog("Vulkan Reflex: NvAPI Vulkan entry points incomplete init=%p destroy=%p set=%p sleep=%p",
                     (void*)init_, (void*)destroy_, (void*)setSleepMode_, (void*)sleep_);
        }
    }

    void PrepareLocked() {
        if (initialized_ || legacyGameOwned_ || device_ == VK_NULL_HANDLE || !dispatch_) {
            return;
        }
        // The single NvAPI init point for Vulkan: never reached in a translation
        // wrapper process, whatever asked for availability.
        if (OwnNvApiVulkanStateBlocked()) {
            return;
        }
        ResolveFunctionsLocked();
        if (!init_ || !destroy_ || !setSleepMode_ || !sleep_) {
            return;
        }
        const uint64_t now = GetTickCount64();
        if (now < nextInitAttemptTick_) {
            return;
        }
        nextInitAttemptTick_ = now + 1000;

        if (DetectLegacyGameContextLocked()) {
            return;
        }

        // A game-owned context only needs the persistent SetSleepMode call.
        // CE-created contexts additionally need a timeline-semaphore wait to
        // consume each NvAPI_Vulkan_Sleep signal.
        if (!dispatch_->fp_vkWaitSemaphores) {
            return;
        }

        HANDLE signalSemaphore = nullptr;
        const int status = init_(AsHandle(device_), &signalSemaphore);
        if (status != kNvApiOk || !signalSemaphore) {
            ++initFailureLogCount_;
            if (initFailureLogCount_ <= 3 || (initFailureLogCount_ % 60) == 0) {
                LayerLog("Vulkan Reflex: low-latency device init unavailable status=%d semaphore=%p", status,
                         signalSemaphore);
            }
            return;
        }
        semaphore_ = reinterpret_cast<VkSemaphore>(signalSemaphore);
        initialized_ = true;
        signalValue_ = 0;
        initFailureLogCount_ = 0;
        LayerLog("Vulkan Reflex: native low-latency device ready device=%p semaphore=0x%llx", device_, LayerLogHandle(semaphore_));
    }

    bool DetectLegacyGameContextLocked() {
        if (!getSleepStatus_) {
            return false;
        }
        NvVulkanGetSleepStatusParams statusParams{};
        statusParams.version = MakeVersion(sizeof(statusParams), 1);
        if (getSleepStatus_(AsHandle(device_), &statusParams) != kNvApiOk) {
            return false;
        }
        legacyGameOwned_ = true;
        legacyGameLowLatencyMode_ = statusParams.lowLatencyMode;
        LayerLog("Vulkan Reflex: existing game-owned NvAPI Vulkan context detected lowLatency=%u",
                 statusParams.lowLatencyMode);
        return true;
    }

    // Drops every field that belongs to one game-owned swapchain, and only those: the own-NvAPI
    // state (initialized_, semaphore_, configuredIntervalUs_, legacy*) is not this swapchain's and
    // keeps its own teardown in DestroyLocked.
    void ForgetModernSwapchainLocked(VkDevice device, VkSwapchainKHR swapchain) {
        if (device != device_ || swapchain == VK_NULL_HANDLE || swapchain != modernSwapchain_) {
            return;
        }
        modernSwapchain_ = VK_NULL_HANDLE;
        modernConfiguredIntervalUs_ = 0;
        modernSleepObserved_ = false;
        modernLastGameSleepTick_ = 0;
    }

    void ClearLocked() {
        // modernSwapchain_ only ever holds a handle the layer has not seen destroyed: both destroy
        // paths drop the record first (ForgetSwapchain from Capture_vkDestroySwapchainKHR, and the
        // device path in ShutdownDevice), so the restore below cannot name a freed swapchain.
        if (modernConfiguredIntervalUs_ != 0 && modernSwapchain_ != VK_NULL_HANDLE && dispatch_ &&
            dispatch_->fp_vkSetLatencySleepModeNV) {
            VkLatencySleepModeInfoNV params = modernGameSleepMode_;
            params.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV;
            const VkResult result = dispatch_->fp_vkSetLatencySleepModeNV(device_, modernSwapchain_, &params);
            if (result != VK_SUCCESS) {
                LayerLog("Vulkan Reflex: failed to restore game VK_NV_low_latency2 mode result=%d",
                         static_cast<int>(result));
            }
        }
        modernConfiguredIntervalUs_ = 0;
        // Restoring the game's mode above is the whole job in a translated process: no own state
        // was ever created there, so no NvAPI Vulkan entry point may be reached.
        if (OwnNvApiVulkanStateBlocked() || (!initialized_ && !legacyGameOwned_) || configuredIntervalUs_ == 0 ||
            !setSleepMode_) {
            configuredIntervalUs_ = 0;
            return;
        }
        NvVulkanSetSleepModeParams params{};
        params.version = MakeVersion(sizeof(params), 1);
        params.lowLatencyMode = legacyGameOwned_ ? legacyGameLowLatencyMode_ : 0;
        const int status = setSleepMode_(AsHandle(device_), &params);
        if (status != kNvApiOk) {
            LayerLog("Vulkan Reflex: failed to clear driver pacing status=%d", status);
        }
        configuredIntervalUs_ = 0;
    }

    void DestroyLocked() {
        ClearLocked();
        // Deliberately not gated: initialized_ can only be set where CE was allowed to create its
        // own state, and that state has to be destroyed there - a leaked NvAPI Vulkan context is
        // worse than the call, whatever the fact says by now.
        if (initialized_ && destroy_ && device_ != VK_NULL_HANDLE) {
            const int status = destroy_(AsHandle(device_));
            if (status != kNvApiOk) {
                LayerLog("Vulkan Reflex: low-latency device destroy failed status=%d", status);
            }
        }
        initialized_ = false;
        legacyGameOwned_ = false;
        legacyGameLowLatencyMode_ = 0;
        semaphore_ = VK_NULL_HANDLE;
        signalValue_ = 0;
        modernSwapchain_ = VK_NULL_HANDLE;
        modernLastGameSleepTick_ = 0;
        modernSetObserved_ = false;
        modernSleepObserved_ = false;
        nextGameStatusAttemptTick_ = 0;
    }

    void FailLocked() {
        DestroyLocked();
        nextInitAttemptTick_ = GetTickCount64() + 1000;
    }

    std::mutex mutex_;
    VkDevice device_ = VK_NULL_HANDLE;
    DeviceDispatch* dispatch_ = nullptr;
    VkSemaphore semaphore_ = VK_NULL_HANDLE;
    uint64_t signalValue_ = 0;
    uint64_t nextInitAttemptTick_ = 0;
    uint64_t nextGameStatusAttemptTick_ = 0;
    uint32_t configuredIntervalUs_ = 0;
    uint32_t modernConfiguredIntervalUs_ = 0;
    uint32_t initFailureLogCount_ = 0;
    bool initialized_ = false;
    bool legacyGameOwned_ = false;
    uint8_t legacyGameLowLatencyMode_ = 0;
    bool loggedIncomplete_ = false;
    bool modernSetObserved_ = false;
    bool modernSleepObserved_ = false;
    uint64_t modernLastGameSleepTick_ = 0;
    VkSwapchainKHR modernSwapchain_ = VK_NULL_HANDLE;
    VkLatencySleepModeInfoNV modernGameSleepMode_{VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV, nullptr, VK_FALSE, VK_FALSE, 0};
    NvApiVulkanInit init_ = nullptr;
    NvApiVulkanDestroy destroy_ = nullptr;
    NvApiVulkanGetSleepStatus getSleepStatus_ = nullptr;
    NvApiVulkanSetSleepMode setSleepMode_ = nullptr;
    NvApiVulkanSleep sleep_ = nullptr;
};

inline VulkanReflexLimiter g_VulkanReflexLimiter;

inline NativeFpsPacingBackend GetVulkanNativeFpsPacingBackend() {
    NativeFpsPacingBackend backend{};
    backend.context = &g_VulkanReflexLimiter;
    backend.isAvailable = [](void* context) { return static_cast<VulkanReflexLimiter*>(context)->IsAvailable(); };
    backend.isGameActive = [](void* context) { return static_cast<VulkanReflexLimiter*>(context)->IsGameActive(); };
    backend.setTargetFps = [](void* context, int fps) {
        return static_cast<VulkanReflexLimiter*>(context)->SetTargetFps(fps);
    };
    backend.sleep = [](void* context, int64_t* waitUs) {
        return static_cast<VulkanReflexLimiter*>(context)->Sleep(waitUs);
    };
    backend.clear = [](void* context) { static_cast<VulkanReflexLimiter*>(context)->Clear(); };
    backend.name = "Vulkan Reflex";
    return backend;
}
