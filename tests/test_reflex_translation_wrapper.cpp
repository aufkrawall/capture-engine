#include <gtest/gtest.h>
#include <windows.h>

#include <cstdint>
#include <string>
#include <utility>

#include "hook/pacing/reflex_limiter.h"
#include "hook/pacing/reflex_limiter_detail/translation_wrapper.h"
#include "hook/vulkan_layer/vulkan_reflex_limiter.h"

// Heroes of the Storm on DXVK (20261026): vulkan_layer.log shows
// "ReflexLimiter: Ready (SetSleepMode=..., Sleep=..., inlineHooks=0)" and then
// "FPS Limiter: Reflex became available (nvapi64.dll loaded late)" in a process whose
// only D3D11 implementation is DXVK's d3d11.dll. No NVIDIA D3D11 device exists behind
// those Present hooks, so NvAPI_D3D_SetSleepMode/NvAPI_D3D_Sleep and the
// nvapi_QueryInterface wrappers can pace nothing there - and the same second the
// game's play thread entered a repeating 0xC0000420 (STATUS_ASSERTION_FAILURE) storm.
//
// The fact that may suppress native low-latency pacing is therefore the implementation
// in front of this limiter, never "a wrapper DLL is mapped in this process": a native
// D3D12 title can map DXVK's d3d11.dll for a D3D11 UI path and still present on a real
// NVIDIA device, and it must keep Reflex, DRS overrides and flip metering.
namespace {

using ce::reflex_translation_wrapper::IsD3D11TranslationEngine;
using ce::reflex_translation_wrapper::IsReplacementD3D11ImplementationPath;

constexpr uintptr_t kFakeD3DDevice = 0x6789;
constexpr uintptr_t kFakeVkDevice = 0x1234;
constexpr uintptr_t kFakeSwapchain = 0x5678;

// A replacement D3D11 implementation next to the executable: DXVK, DXUP and any future
// D3D11 shim ship their own d3d11.dll there.
constexpr char kReplacementD3D11Path[] = "C:\\Games\\Title\\bin\\d3d11.dll";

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

std::string SystemDllPath(const char* fileName) {
    char directory[MAX_PATH] = {};
    const UINT length = GetSystemDirectoryA(directory, MAX_PATH);
    return std::string(directory, length) + "\\" + fileName;
}

// Every native device this limiter can meet - D3D11 from the system's own d3d11.dll, D3D12,
// and a native D3D11 device whose vtable an overlay rewrote - is implemented by a module
// that is not a replacement d3d11.dll. A COM object whose QueryInterface lives in this test
// binary is exactly that shape, and it drives the real vtable resolution.
void ForeignImplementationQueryInterface() {}

IUnknown* ForeignImplementationDevice() {
    struct DeviceObject {
        void** vtable;
    };
    static void* vtableEntry = reinterpret_cast<void*>(&ForeignImplementationQueryInterface);
    static DeviceObject object{&vtableEntry};
    return reinterpret_cast<IUnknown*>(&object);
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
        ClearFact();
        InstallRecordingSetSleepMode();
    }

    void TearDown() override {
        g_ReflexLimiter.Shutdown();
        ClearFact();
        g_FGCompat.SetDLSSFGActive(false);
        g_FGCompat.SetFSRFGActive(false);
        g_FGCompat.SetHeuristicFSRFGActive(false);
    }

    static void ClearFact() {
        g_ReflexLimiter.TestClearTranslationWrapperSuppressionForUnitTest();
    }

    static void InstallRecordingSetSleepMode() {
        g_ReflexLimiter.TestInstallSetSleepModeForUnitTest(&RecordingSetSleepMode, FakeD3DDevice());
        ResetSetSleepModeRecorder();
    }
};

// Which module implements the device decides, so every replacement is covered without a
// name check, and Microsoft's own d3d11.dll is never mistaken for one.
TEST(ReflexTranslationWrapperPolicyTest, ReplacementD3D11ImplementationIsDecidedByModuleIdentity) {
    EXPECT_FALSE(IsReplacementD3D11ImplementationPath(SystemDllPath("d3d11.dll").c_str()))
        << "native Direct3D 11 runs on the system's own d3d11.dll";
    EXPECT_FALSE(IsReplacementD3D11ImplementationPath(SystemDllPath("D3D11.DLL").c_str()))
        << "the file name is compared without case";

    EXPECT_TRUE(IsReplacementD3D11ImplementationPath(kReplacementD3D11Path));
    EXPECT_TRUE(IsReplacementD3D11ImplementationPath("C:\\Games\\Title\\bin\\d3d11.dll"));
    EXPECT_TRUE(IsReplacementD3D11ImplementationPath("C:\\Games\\Title\\bin\\D3D11.DLL"));
    EXPECT_TRUE(IsReplacementD3D11ImplementationPath("C:/Games/Title/bin/d3d11.dll"));
    EXPECT_TRUE(IsReplacementD3D11ImplementationPath("C:\\Games\\system32\\d3d11.dll"))
        << "a folder that merely shares the name is not the system directory";

    EXPECT_FALSE(IsReplacementD3D11ImplementationPath(SystemDllPath("dxgi.dll").c_str()))
        << "a ReShade-style DXGI proxy keeps its vtable entries in its own dxgi.dll";
    EXPECT_FALSE(IsReplacementD3D11ImplementationPath("C:\\Games\\Title\\bin\\dxgi.dll"));
    EXPECT_FALSE(IsReplacementD3D11ImplementationPath(SystemDllPath("d3d12.dll").c_str()))
        << "the D3D12 device path is not a D3D11 implementation";
    EXPECT_FALSE(IsReplacementD3D11ImplementationPath("C:\\Games\\Title\\D3D12Core.dll"));
    EXPECT_FALSE(IsReplacementD3D11ImplementationPath("C:\\Games\\Title\\bin\\d3d11.dll.bak"));
    EXPECT_FALSE(IsReplacementD3D11ImplementationPath(nullptr));
    EXPECT_FALSE(IsReplacementD3D11ImplementationPath(""));
}

// The Vulkan layer answers the same question from the engine name it reads at
// vkCreateInstance; "vkd3d" belongs to the D3D12 flip-metering bridge's own predicate.
TEST(ReflexTranslationWrapperPolicyTest, TranslationEngineNameDecidesTheVulkanPath) {
    EXPECT_TRUE(IsD3D11TranslationEngine("DXVK"));
    EXPECT_TRUE(IsD3D11TranslationEngine("dxvk"));
    EXPECT_TRUE(IsD3D11TranslationEngine("Dxvk"));

    EXPECT_FALSE(IsD3D11TranslationEngine("MyEngine"));
    EXPECT_FALSE(IsD3D11TranslationEngine("vkd3d"));
    EXPECT_FALSE(IsD3D11TranslationEngine(""));
    EXPECT_FALSE(IsD3D11TranslationEngine(nullptr));
}

// The regression this fact exists for: a device implemented by something other than a
// replacement d3d11.dll keeps native low-latency pacing, whatever the process maps.
TEST_F(ReflexTranslationWrapperTest, NativeDeviceKeepsNativeLowLatency) {
    g_ReflexLimiter.SetDevice(ForeignImplementationDevice());
    ASSERT_FALSE(g_ReflexLimiter.IsTranslationWrapperSuppressed());

    g_ReflexLimiter.SetTargetFps(60);
    ASSERT_TRUE(g_ReflexLimiter.PushFpsLimit());
    ASSERT_EQ(g_setSleepModeCalls, 1);
    EXPECT_EQ(g_setSleepModeParams[0].minimumIntervalUs, 16666u);
    EXPECT_TRUE(g_ReflexLimiter.IsActive());
}

// The gate itself, with the state re-armed after the fact: it would pass by accident if it
// only observed what SuppressForTranslationWrapper had cleared.
TEST_F(ReflexTranslationWrapperTest, ReplacedD3D11DeviceSuppressesEveryEntryPoint) {
    g_ReflexLimiter.TestNoteD3D11ImplementationPathForUnitTest(kReplacementD3D11Path);
    ASSERT_TRUE(g_ReflexLimiter.IsTranslationWrapperSuppressed());

    InstallRecordingSetSleepMode();
    g_ReflexLimiter.SetDevice(FakeD3DDevice());
    g_ReflexLimiter.SetTargetFps(60);

    EXPECT_FALSE(g_ReflexLimiter.IsAvailable()) << "the FPS limiter has to fall back to its own timer";
    EXPECT_FALSE(g_ReflexLimiter.Init()) << "no nvapi64.dll resolution and no nvapi_QueryInterface hook";
    EXPECT_FALSE(g_ReflexLimiter.HasDevice()) << "a replaced implementation's device cannot be paced";
    EXPECT_EQ(g_ReflexLimiter.GetTargetIntervalUs(), 0u);
    EXPECT_FALSE(g_ReflexLimiter.PushFpsLimit());
    EXPECT_FALSE(g_ReflexLimiter.Sleep());
    EXPECT_FALSE(g_ReflexLimiter.IsActive());
    EXPECT_EQ(g_setSleepModeCalls, 0) << "NvAPI_D3D_SetSleepMode must not be called at all";
}

// A renderer that starts on a device it cannot judge and only later hands over one from a
// replacement implementation must still be gated: nothing here remembers a negative answer.
TEST_F(ReflexTranslationWrapperTest, ReplacementKnownOnlyAfterANativeDeviceStillSuppresses) {
    g_ReflexLimiter.SetDevice(ForeignImplementationDevice());
    g_ReflexLimiter.SetTargetFps(60);
    ASSERT_TRUE(g_ReflexLimiter.PushFpsLimit());
    ASSERT_EQ(g_setSleepModeCalls, 1);

    g_ReflexLimiter.TestNoteD3D11ImplementationPathForUnitTest(kReplacementD3D11Path);

    EXPECT_TRUE(g_ReflexLimiter.IsTranslationWrapperSuppressed());
    EXPECT_FALSE(g_ReflexLimiter.IsAvailable());
    EXPECT_FALSE(g_ReflexLimiter.PushFpsLimit());
    EXPECT_FALSE(g_ReflexLimiter.Sleep());
    EXPECT_EQ(g_setSleepModeCalls, 1) << "the replacement must never reach the driver";
}

// A genuine native Vulkan game with a real Reflex interposer keeps its pacing; a D3D11 game
// DXVK presents on Vulkan does not, and the engine name is the only fact that decides.
TEST(ReflexTranslationWrapperVulkanTest, EngineNameDecidesTheVulkanNativePath) {
    g_ReflexLimiter.TestClearTranslationWrapperSuppressionForUnitTest();
    NoteApplicationEngineNameForNativeLowLatency("MyNativeVulkanGame");
    ASSERT_FALSE(g_ReflexLimiter.IsTranslationWrapperSuppressed());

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

    NoteApplicationEngineNameForNativeLowLatency("DXVK");
    EXPECT_TRUE(g_ReflexLimiter.IsTranslationWrapperSuppressed());
    EXPECT_FALSE(limiter.IsAvailable());
    EXPECT_FALSE(limiter.IsGameActive());
    EXPECT_FALSE(limiter.SetTargetFps(30));
    EXPECT_FALSE(limiter.Sleep(&waitUs));
    EXPECT_EQ(waitUs, 0);
    limiter.Clear();
    EXPECT_EQ(g_setLatencySleepModeCalls, 1) << "no NvAPI Vulkan state for a D3D11 game on Vulkan";

    g_ReflexLimiter.TestClearTranslationWrapperSuppressionForUnitTest();
    g_ReflexLimiter.Shutdown();
}

// The fact follows the implementation alone: which frame-generation runtime is active must
// not change it in either direction.
TEST_F(ReflexTranslationWrapperTest, GateIgnoresTheActiveFrameGenerationRuntime) {
    auto outcome = [](bool replacedImplementation) {
        g_ReflexLimiter.TestClearTranslationWrapperSuppressionForUnitTest();
        InstallRecordingSetSleepMode();
        if (replacedImplementation) {
            g_ReflexLimiter.TestNoteD3D11ImplementationPathForUnitTest(kReplacementD3D11Path);
        }
        g_ReflexLimiter.SetTargetFps(60);
        const bool pushed = g_ReflexLimiter.PushFpsLimit();
        return std::pair<bool, int>{pushed, g_setSleepModeCalls};
    };

    const std::pair<bool, int> replaced = outcome(true);
    const std::pair<bool, int> native = outcome(false);
    EXPECT_FALSE(replaced.first);
    EXPECT_EQ(replaced.second, 0);
    EXPECT_TRUE(native.first);
    EXPECT_EQ(native.second, 1);

    g_FGCompat.SetHeuristicFSRFGActive(false);
    g_FGCompat.SetFSRFGActive(false);
    g_FGCompat.SetXeFGState(false, false, 0);
    g_FGCompat.SetDLSSFGActive(true, 4);
    ASSERT_EQ(g_FGCompat.GetRuntimeMode(), ce::fg_runtime::RuntimeMode::kDLSSFG);
    EXPECT_EQ(outcome(true), replaced) << "DLSS FG 4x";
    EXPECT_EQ(outcome(false), native) << "DLSS FG 4x";

    g_FGCompat.SetDLSSFGActive(false);
    g_FGCompat.SetFSRFGActive(true);
    ASSERT_EQ(g_FGCompat.GetRuntimeMode(), ce::fg_runtime::RuntimeMode::kFSRFG);
    EXPECT_EQ(outcome(true), replaced) << "FSR FG";
    EXPECT_EQ(outcome(false), native) << "FSR FG";
}

}  // namespace
