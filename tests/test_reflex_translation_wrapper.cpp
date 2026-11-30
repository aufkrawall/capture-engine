#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <utility>

#include "hook/pacing/reflex_limiter.h"
#include "hook/vulkan_layer/vulkan_reflex_limiter.h"
#include "source_fragment_reader.h"

// Heroes of the Storm on DXVK (20261026): vulkan_layer.log shows
// "ReflexLimiter: Ready (SetSleepMode=..., Sleep=..., inlineHooks=0)" and then
// "FPS Limiter: Reflex became available (nvapi64.dll loaded late)" in a process whose
// only D3D11 implementation is DXVK's d3d11.dll. No NVIDIA D3D11 device exists behind
// those Present hooks, so NvAPI_D3D_SetSleepMode/NvAPI_D3D_Sleep and the
// nvapi_QueryInterface wrappers can pace nothing there - and the same second the
// game's play thread entered a repeating 0xC0000420 (STATUS_ASSERTION_FAILURE) storm.
//
// The translation-wrapper gate must therefore keep every NvAPI path out of such a
// process, while a native D3D11 device and a native Vulkan game keep exactly what they
// had, whatever frame-generation runtime is active.
namespace {

constexpr uintptr_t kFakeD3DDevice = 0x6789;
constexpr uintptr_t kFakeVkDevice = 0x1234;
constexpr uintptr_t kFakeSwapchain = 0x5678;

NV_SET_SLEEP_MODE_PARAMS g_setSleepModeParams[4]{};
int g_setSleepModeCalls = 0;
VkLatencySleepModeInfoNV g_latencySleepModeInfo{};
int g_setLatencySleepModeCalls = 0;

IUnknown* FakeD3DDevice() {
    return reinterpret_cast<IUnknown*>(kFakeD3DDevice);
}

VkDevice FakeVkDevice() {
    return reinterpret_cast<VkDevice>(kFakeVkDevice);
}

VkSwapchainKHR FakeSwapchain() {
    return reinterpret_cast<VkSwapchainKHR>(kFakeSwapchain);
}

NvAPI_Status __cdecl RecordingSetSleepMode(IUnknown*, NV_SET_SLEEP_MODE_PARAMS* params) {
    if (params && g_setSleepModeCalls < 4) {
        g_setSleepModeParams[g_setSleepModeCalls] = *params;
    }
    ++g_setSleepModeCalls;
    return NVAPI_OK;
}

void ResetSetSleepModeRecorder() {
    g_setSleepModeCalls = 0;
    for (auto& params : g_setSleepModeParams) {
        params = {};
    }
}

// What the driver answers when the game-owned VK_NV_low_latency2 state is retargeted.
VKAPI_ATTR VkResult VKAPI_CALL RecordingSetLatencySleepMode(VkDevice, VkSwapchainKHR,
                                                            const VkLatencySleepModeInfoNV* info) {
    if (info) {
        g_latencySleepModeInfo = *info;
    }
    ++g_setLatencySleepModeCalls;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL RecordingLatencySleep(VkDevice, VkSwapchainKHR, const VkLatencySleepInfoNV*) {
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL RecordingWaitSemaphores(VkDevice, const VkSemaphoreWaitInfo*, uint64_t) {
    return VK_SUCCESS;
}

class ReflexTranslationWrapperTest : public ::testing::Test {
protected:
    void SetUp() override {
        ClearGate();
        InstallRecordingSetSleepMode();
    }

    void TearDown() override {
        g_ReflexLimiter.Shutdown();
        ClearGate();
        g_FGCompat.SetDLSSFGActive(false);
        g_FGCompat.SetFSRFGActive(false);
        g_FGCompat.SetHeuristicFSRFGActive(false);
    }

    static void ClearGate() {
        g_ReflexLimiter.TestClearTranslationWrapperSuppressionForUnitTest();
    }

    static void InstallRecordingSetSleepMode() {
        g_ReflexLimiter.TestInstallSetSleepModeForUnitTest(&RecordingSetSleepMode, FakeD3DDevice());
        ResetSetSleepModeRecorder();
    }
};

// The gate above all: a wrapper process never resolves, pushes or sleeps.
TEST_F(ReflexTranslationWrapperTest, WrapperProcessNeverReachesNativeLowLatency) {
    g_ReflexLimiter.SuppressForTranslationWrapper("DXVK d3d11.dll");
    ASSERT_TRUE(g_ReflexLimiter.IsTranslationWrapperSuppressed());
    EXPECT_FALSE(g_ReflexLimiter.IsAvailable()) << "the FPS limiter has to fall back to its own timer";
    EXPECT_FALSE(g_ReflexLimiter.Init()) << "no nvapi64.dll resolution and no nvapi_QueryInterface hook";

    g_ReflexLimiter.SetDevice(FakeD3DDevice());
    EXPECT_FALSE(g_ReflexLimiter.HasDevice()) << "a translation wrapper's device cannot be paced";
    g_ReflexLimiter.SetTargetFps(60);
    EXPECT_EQ(g_ReflexLimiter.GetTargetIntervalUs(), 0u);
    EXPECT_FALSE(g_ReflexLimiter.PushFpsLimit());
    EXPECT_FALSE(g_ReflexLimiter.Sleep());
    EXPECT_FALSE(g_ReflexLimiter.IsActive());
    EXPECT_EQ(g_setSleepModeCalls, 0) << "NvAPI_D3D_SetSleepMode must not be called at all";
}

// The regression guard for the gate: the same limiter state pushes while the device
// is a real D3D11 one, so the test above fails for the gate and not for a stub.
TEST_F(ReflexTranslationWrapperTest, NativeD3DDeviceKeepsItsDriverPush) {
    g_ReflexLimiter.SetTargetFps(60);
    ASSERT_TRUE(g_ReflexLimiter.PushFpsLimit());
    ASSERT_EQ(g_setSleepModeCalls, 1);
    EXPECT_EQ(g_setSleepModeParams[0].minimumIntervalUs, 16666u);
    EXPECT_TRUE(g_ReflexLimiter.IsActive());
}

// A genuine native Vulkan game with a real Reflex interposer keeps its pacing: the
// gate is the wrapper fact only, never "the Vulkan layer is active".
TEST(ReflexTranslationWrapperVulkanTest, NativeVulkanKeepsDriverSignaledPacing) {
    g_ReflexLimiter.TestClearTranslationWrapperSuppressionForUnitTest();
    DeviceDispatch dispatch{};
    dispatch.fp_vkSetLatencySleepModeNV = &RecordingSetLatencySleepMode;
    dispatch.fp_vkWaitSemaphores = &RecordingWaitSemaphores;
    g_setLatencySleepModeCalls = 0;

    VulkanReflexLimiter limiter;
    limiter.SetDevice(FakeVkDevice(), &dispatch);
    VkLatencySleepInfoNV sleepInfo{};
    sleepInfo.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_INFO_NV;
    ASSERT_EQ(limiter.InterceptSleep(FakeVkDevice(), FakeSwapchain(), &sleepInfo, &RecordingLatencySleep),
              VK_SUCCESS);

    EXPECT_TRUE(limiter.SetTargetFps(60)) << "a native Vulkan game keeps driver pacing";
    ASSERT_EQ(g_setLatencySleepModeCalls, 1);
    // VK_NV_low_latency2 wants the nearest whole microsecond; the D3D push floors.
    EXPECT_EQ(g_latencySleepModeInfo.minimumIntervalUs, 16667u);

    int64_t waitUs = 1;
    EXPECT_TRUE(limiter.Sleep(&waitUs)) << "the game owns the sleep; CE only keeps its interval";
    EXPECT_EQ(waitUs, 0);

    g_ReflexLimiter.SuppressForTranslationWrapper("DXVK d3d11.dll");
    EXPECT_FALSE(limiter.IsAvailable());
    EXPECT_FALSE(limiter.IsGameActive());
    EXPECT_FALSE(limiter.SetTargetFps(30));
    EXPECT_FALSE(limiter.Sleep(&waitUs));
    EXPECT_EQ(waitUs, 0);
    limiter.Clear();
    EXPECT_EQ(g_setLatencySleepModeCalls, 1) << "no NvAPI Vulkan state in a translation wrapper process";

    g_ReflexLimiter.TestClearTranslationWrapperSuppressionForUnitTest();
    g_ReflexLimiter.Shutdown();
}

// The gate follows the wrapper fact alone: which frame-generation runtime is active
// must not change it in either direction.
TEST_F(ReflexTranslationWrapperTest, GateIgnoresTheActiveFrameGenerationRuntime) {
    auto outcome = [](bool translationWrapper) {
        g_ReflexLimiter.TestClearTranslationWrapperSuppressionForUnitTest();
        InstallRecordingSetSleepMode();
        if (translationWrapper) {
            g_ReflexLimiter.SuppressForTranslationWrapper("DXVK d3d11.dll");
        }
        g_ReflexLimiter.SetTargetFps(60);
        const bool pushed = g_ReflexLimiter.PushFpsLimit();
        return std::pair<bool, int>{pushed, g_setSleepModeCalls};
    };

    const std::pair<bool, int> wrapperWithoutFG = outcome(true);
    const std::pair<bool, int> nativeWithoutFG = outcome(false);
    EXPECT_FALSE(wrapperWithoutFG.first);
    EXPECT_EQ(wrapperWithoutFG.second, 0);
    EXPECT_TRUE(nativeWithoutFG.first);
    EXPECT_EQ(nativeWithoutFG.second, 1);

    g_FGCompat.SetHeuristicFSRFGActive(false);
    g_FGCompat.SetFSRFGActive(false);
    g_FGCompat.SetXeFGState(false, false, 0);
    g_FGCompat.SetDLSSFGActive(true, 4);
    ASSERT_EQ(g_FGCompat.GetRuntimeMode(), ce::fg_runtime::RuntimeMode::kDLSSFG);
    EXPECT_EQ(outcome(true), wrapperWithoutFG) << "DLSS FG 4x";
    EXPECT_EQ(outcome(false), nativeWithoutFG) << "DLSS FG 4x";

    g_FGCompat.SetDLSSFGActive(false);
    g_FGCompat.SetFSRFGActive(true);
    ASSERT_EQ(g_FGCompat.GetRuntimeMode(), ce::fg_runtime::RuntimeMode::kFSRFG);
    EXPECT_EQ(outcome(true), wrapperWithoutFG) << "FSR FG";
    EXPECT_EQ(outcome(false), nativeWithoutFG) << "FSR FG";
}

// The runtime case above cannot observe nvapi64.dll in a test process, so pin the
// order that makes it impossible instead: no resolution before the gate.
TEST(ReflexTranslationWrapperSourceTest, InitGatesBeforeItLooksAtNvApi) {
    const std::string init = ce::test_source::ReadFile(ce::test_source::FindSource("hook", "nvapi_hooks.h"));
    ASSERT_FALSE(init.empty());

    const size_t gate = init.find("if (TranslationWrapperBlocksNativePacing())");
    const size_t resolve = init.find("GetModuleHandleW(L\"nvapi64.dll\")");
    ASSERT_NE(gate, std::string::npos) << "ReflexLimiter::Init must run the gate";
    ASSERT_NE(resolve, std::string::npos);
    EXPECT_LT(gate, resolve) << "the gate must settle before nvapi64.dll is resolved";
}

// The layer answers the question with its own probe, which a test process cannot run
// for the layer build, so pin where the fact enters the process-wide gate.
TEST(ReflexTranslationWrapperSourceTest, LayerFeedsTheGateFromItsOwnProbe) {
    const std::string reflex =
        ce::test_source::ReadFile(ce::test_source::FindSource("hook", "vulkan_reflex_limiter.h"));
    ASSERT_FALSE(reflex.empty());

    const size_t setDevice = reflex.find("void SetDevice(VkDevice device, DeviceDispatch* dispatch) {");
    ASSERT_NE(setDevice, std::string::npos);
    const size_t probe = reflex.find("IsDXVKD3D11WrapperLoaded()", setDevice);
    ASSERT_NE(probe, std::string::npos) << "the layer's own wrapper probe installs the gate";
    const size_t lock = reflex.find("std::lock_guard<std::mutex> lock(mutex_);", setDevice);
    ASSERT_NE(lock, std::string::npos);
    EXPECT_LT(probe, lock) << "probe before taking the limiter lock";
}

}  // namespace
