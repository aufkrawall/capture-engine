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
// in front of this limiter, never "a wrapper DLL is mapped in this process", and it is
// tri-state: while it is unknown Init() must not resolve NvAPI at all, because the IAT
// patch it installs cannot be taken back if the device later turns out to be a wrapper's.
namespace {

// The policy table below describes a process that presents through Vulkan, which is the case
// the discriminator has to catch; DecideProxy below pins the other side of it.
ce::reflex_translation_wrapper::ImplementationDecision Decide(const char* path) {
    return ce::reflex_translation_wrapper::DecideDeviceImplementation(path, true);
}
using ce::reflex_translation_wrapper::ImplementationDecision;
using ce::reflex_translation_wrapper::IsD3DToVulkanTranslationEngine;

using Implementation = ReflexLimiter::Implementation;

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

// An address in another module, the shape a vtable hook leaves behind: CE's identity hook replaces
// slot 0 of every device it hooks with its own detour, so a slot read after that hook names CE and
// not the implementation behind the device.
void* ForeignCodeAddress() {
    HMODULE kernel = GetModuleHandleA("kernel32.dll");
    return kernel ? reinterpret_cast<void*>(GetProcAddress(kernel, "GetSystemDirectoryA")) : nullptr;
}

// A COM object whose first word is a function table, as every COM object's is.
struct FakeComDevice {
    void* const* table;
};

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

// The NvAPI Vulkan entry points VulkanReflexLimiter would otherwise resolve from nvapi64.dll. A test
// process has no device to hand that driver, so they are recorded instead: what the own-state gate
// holds back is then a call that did or did not happen, never a real driver call with a fake handle.
constexpr uintptr_t kFakeNvApiVulkanSemaphore = 0x9001;
int g_nvApiVulkanInitCalls = 0;
int g_nvApiVulkanDestroyCalls = 0;
int g_nvApiVulkanSetSleepModeCalls = 0;
int g_nvApiVulkanSleepCalls = 0;

int __cdecl RecordingNvApiVulkanInit(HANDLE, HANDLE* semaphore) {
    ++g_nvApiVulkanInitCalls;
    if (semaphore) {
        *semaphore = reinterpret_cast<HANDLE>(kFakeNvApiVulkanSemaphore);
    }
    return 0;
}

int __cdecl RecordingNvApiVulkanDestroy(HANDLE) {
    ++g_nvApiVulkanDestroyCalls;
    return 0;
}

int __cdecl RecordingNvApiVulkanSetSleepMode(HANDLE, VulkanReflexLimiter::NvVulkanSetSleepModeParams*) {
    ++g_nvApiVulkanSetSleepModeCalls;
    return 0;
}

int __cdecl RecordingNvApiVulkanSleep(HANDLE, uint64_t) {
    ++g_nvApiVulkanSleepCalls;
    return 0;
}

void ResetNvApiVulkanRecorder() {
    g_nvApiVulkanInitCalls = 0;
    g_nvApiVulkanDestroyCalls = 0;
    g_nvApiVulkanSetSleepModeCalls = 0;
    g_nvApiVulkanSleepCalls = 0;
}

void InstallNvApiVulkanRecorder(VulkanReflexLimiter& limiter) {
    limiter.TestInstallNvApiVulkanEntryPointsForUnitTest(&RecordingNvApiVulkanInit, &RecordingNvApiVulkanDestroy,
                                                         &RecordingNvApiVulkanSetSleepMode,
                                                         &RecordingNvApiVulkanSleep);
}

class ReflexTranslationWrapperTest : public ::testing::Test {
protected:
    void SetUp() override {
        g_ReflexLimiter.TestResetImplementationForUnitTest();
        InstallRecordingSetSleepMode();
    }

    void TearDown() override {
        g_ReflexLimiter.Shutdown();
        g_ReflexLimiter.TestResetImplementationForUnitTest();
        g_FGCompat.SetDLSSFGActive(false);
        g_FGCompat.SetFSRFGActive(false);
        g_FGCompat.SetHeuristicFSRFGActive(false);
    }

    static void InstallRecordingSetSleepMode() {
        g_ReflexLimiter.TestInstallSetSleepModeForUnitTest(&RecordingSetSleepMode, FakeD3DDevice());
        ResetSetSleepModeRecorder();
    }
};

// Which module implements the device decides, so every replacement is covered without a
// name check, Microsoft's own d3d11.dll is never mistaken for one, and a probe that could
// not answer stays "unresolved" instead of becoming an answer.
TEST(ReflexTranslationWrapperPolicyTest, DeviceImplementationIsDecidedByModuleIdentity) {
    EXPECT_EQ(Decide(SystemDllPath("d3d11.dll").c_str()), ImplementationDecision::kNative)
        << "native Direct3D 11 runs on the system's own d3d11.dll";
    EXPECT_EQ(Decide(SystemDllPath("D3D11.DLL").c_str()), ImplementationDecision::kNative)
        << "the file name is compared without case";
    EXPECT_EQ(Decide(("\\\\?\\" + SystemDllPath("d3d11.dll")).c_str()),
              ImplementationDecision::kNative)
        << "a verbatim path prefix must not turn the system directory into a replacement";

    EXPECT_EQ(Decide(kReplacementD3D11Path), ImplementationDecision::kReplacementD3D11);
    EXPECT_EQ(Decide("C:\\Games\\Title\\bin\\D3D11.DLL"),
              ImplementationDecision::kReplacementD3D11);
    EXPECT_EQ(Decide("C:/Games/Title/bin/d3d11.dll"), ImplementationDecision::kReplacementD3D11)
        << "a replacement d3d11.dll that presents through Vulkan is the fact we need";
    EXPECT_EQ(Decide("C:\\Games\\system32\\d3d11.dll"), ImplementationDecision::kReplacementD3D11)
        << "a folder that merely shares the name is not the system directory";

    EXPECT_EQ(Decide(SystemDllPath("dxgi.dll").c_str()), ImplementationDecision::kNative)
        << "a ReShade-style DXGI proxy keeps its vtable entries in its own dxgi.dll";
    EXPECT_EQ(Decide("C:\\Games\\Title\\bin\\dxgi.dll"), ImplementationDecision::kNative);
    EXPECT_EQ(Decide(SystemDllPath("d3d12.dll").c_str()), ImplementationDecision::kNative)
        << "the D3D12 device path is not a D3D11 implementation";
    EXPECT_EQ(Decide("C:\\Games\\Title\\D3D12Core.dll"), ImplementationDecision::kNative);

    EXPECT_EQ(Decide("C:\\Games\\Title\\bin\\d3d11.dll.bak"), ImplementationDecision::kNative)
        << "only a d3d11.dll can be a replacement D3D11 implementation";
    EXPECT_EQ(Decide(nullptr), ImplementationDecision::kUnresolved);
    EXPECT_EQ(Decide(""), ImplementationDecision::kUnresolved);
    // The discriminator: a d3d11.dll outside System32 that does NOT present through Vulkan is a
    // proxy over the real driver (ReShade's d3d11 proxy mode), so it keeps native pacing.
    EXPECT_EQ(ce::reflex_translation_wrapper::DecideDeviceImplementation(kReplacementD3D11Path, false),
              ImplementationDecision::kNative)
        << "a proxy over a real Direct3D 11 device must not suppress native low-latency";
}

// Who implements the device, and nothing about who hooked it. CE's identity hook replaces slot 0 in
// place on every device the process hooks, so a probe that ran after it would resolve CE's detour -
// a module whose file name is not "d3d11.dll" - and call a suppressed device native, which is the
// crash class this fact exists to prevent. The table's own address is where the implementation put
// it and survives the hook.
TEST(ReflexTranslationWrapperPolicyTest, TheTableAddressNamesTheImplementationNotItsFirstEntry) {
    static void* const hookedTable[] = {ForeignCodeAddress(), ForeignCodeAddress()};
    FakeComDevice device{hookedTable};
    ASSERT_NE(hookedTable[0], nullptr) << "the harness needs a second, real module to point at";

    char path[MAX_PATH] = {};
    ASSERT_TRUE(ce::reflex_translation_wrapper::TryGetImplementationModulePath(
        reinterpret_cast<IUnknown*>(&device), path, sizeof(path)));

    char ownModule[MAX_PATH] = {};
    ASSERT_NE(GetModuleFileNameA(nullptr, ownModule, MAX_PATH), 0u);
    EXPECT_STRCASEEQ(path, ownModule) << "the table lives in this module; slot 0 is a hook's address";
}

// A table another module copied out of its image has no image to be named by, so its first entry is
// the only evidence left - and an entry in this module is a hook CE installed, which names nothing.
TEST(ReflexTranslationWrapperPolicyTest, ATableCopiedOutOfImageMemoryFallsBackToItsFirstEntry) {
    auto* table = static_cast<void**>(
        VirtualAlloc(nullptr, 2 * sizeof(void*), MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
    ASSERT_NE(table, nullptr);
    FakeComDevice device{table};

    table[0] = ForeignCodeAddress();
    char path[MAX_PATH] = {};
    ASSERT_TRUE(ce::reflex_translation_wrapper::TryGetImplementationModulePath(
        reinterpret_cast<IUnknown*>(&device), path, sizeof(path)));

    HMODULE entryModule = nullptr;
    ASSERT_TRUE(GetModuleHandleExA(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCSTR>(table[0]), &entryModule));
    char entryPath[MAX_PATH] = {};
    ASSERT_NE(GetModuleFileNameA(entryModule, entryPath, MAX_PATH), 0u);
    EXPECT_STRCASEEQ(path, entryPath) << "the first entry is the only evidence a copied table has";

    table[0] = reinterpret_cast<void*>(&ForeignImplementationQueryInterface);
    char hooked[MAX_PATH] = {};
    EXPECT_FALSE(ce::reflex_translation_wrapper::TryGetImplementationModulePath(
        reinterpret_cast<IUnknown*>(&device), hooked, sizeof(hooked)))
        << "an entry in this module is a hook CE installed, so the probe must stay unanswered";
    EXPECT_STREQ(hooked, "") << "an unanswered probe has to leave the path empty";

    VirtualFree(reinterpret_cast<void*>(table), 0, MEM_RELEASE);
}

// The read every native answer rests on, pinned on its own: slot 0 is the entry, a table that is not
// there has no entry, and an address that cannot be read is refused instead of read. A cast that
// measured the table's own address rather than its first slot goes red here, and so does a check that
// ran after the read instead of before it.
TEST(ReflexTranslationWrapperPolicyTest, FirstTableEntryReadsSlotZeroAndRefusesWhatItCannotRead) {
    void* const slots[] = {ForeignCodeAddress(), reinterpret_cast<void*>(static_cast<uintptr_t>(0x5a5a5a5a))};
    ASSERT_NE(slots[0], nullptr) << "the harness needs a second, real module to point at";
    EXPECT_EQ(ce::reflex_translation_wrapper::FirstTableEntry(slots), slots[0])
        << "the entry is the table's own first slot";
    EXPECT_NE(ce::reflex_translation_wrapper::FirstTableEntry(slots), slots[1]) << "and never the slot beside it";

    EXPECT_EQ(ce::reflex_translation_wrapper::FirstTableEntry(nullptr), nullptr)
        << "a table that is not there has no first entry";
    EXPECT_EQ(
        ce::reflex_translation_wrapper::FirstTableEntry(reinterpret_cast<void* const*>(static_cast<uintptr_t>(0x1))),
        nullptr)
        << "an unreadable table is refused, not read";
}

// The Vulkan layer answers the same question from the engine name it reads at
// vkCreateInstance: every D3D->Vulkan translation layer it knows, and nothing else.
TEST(ReflexTranslationWrapperPolicyTest, TranslationEngineNameDecidesTheVulkanPath) {
    EXPECT_TRUE(IsD3DToVulkanTranslationEngine("DXVK"));
    EXPECT_TRUE(IsD3DToVulkanTranslationEngine("dxvk"));
    EXPECT_TRUE(IsD3DToVulkanTranslationEngine("vkd3d"))
        << "vkd3d presents a D3D12 application on Vulkan; its D3D12 device is no D3D11 one";

    EXPECT_FALSE(IsD3DToVulkanTranslationEngine("MyEngine"));
    EXPECT_FALSE(IsD3DToVulkanTranslationEngine("dxvk-d3d11"));
    EXPECT_FALSE(IsD3DToVulkanTranslationEngine(""));
    EXPECT_FALSE(IsD3DToVulkanTranslationEngine(nullptr));
}

// The ordering the original defect needed: Init() runs from the nvapi64.dll load notification
// and from the FPS limiter's re-check, both before any device is handed over - so it must
// wait for the fact instead of resolving NvAPI for a process it cannot judge yet.
TEST_F(ReflexTranslationWrapperTest, InitDefersUntilTheImplementationIsKnown) {
    g_ReflexLimiter.TestResetImplementationForUnitTest();
    ASSERT_EQ(g_ReflexLimiter.GetImplementation(), Implementation::kUnknown);
    const uint32_t attemptsBefore = g_ReflexLimiter.TestGetNvapiResolutionAttemptsForUnitTest();

    EXPECT_FALSE(g_ReflexLimiter.Init()) << "no device has said whose it is yet";
    EXPECT_EQ(g_ReflexLimiter.TestGetNvapiResolutionAttemptsForUnitTest(), attemptsBefore)
        << "nvapi64.dll must not even be looked at while the fact is unknown";
    EXPECT_FALSE(g_ReflexLimiter.IsAvailable()) << "nothing has been resolved, so nothing is available";

    g_ReflexLimiter.EnsureNvApiQueryInterfaceInterception();
    EXPECT_TRUE(g_ReflexLimiter.TestIsQueryInterfaceInterceptionPendingForUnitTest())
        << "the interception is wanted but must not be installed before the fact is known";

    // A native device publishes the fact, and the deferred work runs at that moment.
    g_ReflexLimiter.SetDevice(ForeignImplementationDevice());
    ASSERT_EQ(g_ReflexLimiter.GetImplementation(), Implementation::kNative);
    EXPECT_GT(g_ReflexLimiter.TestGetNvapiResolutionAttemptsForUnitTest(), attemptsBefore)
        << "a native implementation resolves instead of leaving Reflex off";
    EXPECT_FALSE(g_ReflexLimiter.TestIsQueryInterfaceInterceptionPendingForUnitTest())
        << "the requested interception is served once the fact is native";

    // A replacement device answers the other way and can never re-enable what it forbade.
    const uint32_t attemptsNative = g_ReflexLimiter.TestGetNvapiResolutionAttemptsForUnitTest();
    g_ReflexLimiter.TestNoteD3D11ImplementationPathForUnitTest(kReplacementD3D11Path);
    ASSERT_EQ(g_ReflexLimiter.GetImplementation(), Implementation::kTranslationWrapper);
    EXPECT_FALSE(g_ReflexLimiter.Init());
    EXPECT_EQ(g_ReflexLimiter.TestGetNvapiResolutionAttemptsForUnitTest(), attemptsNative)
        << "a suppressed limiter resolves nothing";
    EXPECT_FALSE(g_ReflexLimiter.IsAvailable());
}

// A process that presents on Vulkan has no Direct3D device to hand over, so the instance's engine
// name is the only evidence the fact ever gets there. It has to answer the fact - that is what
// serves the deferred Init() and the nvapi_QueryInterface interception the DLSS overrides need -
// and an absent or empty name has to answer nothing at all.
TEST_F(ReflexTranslationWrapperTest, VulkanEngineNameServesTheDeferredResolution) {
    g_ReflexLimiter.TestResetImplementationForUnitTest();
    ASSERT_FALSE(g_ReflexLimiter.IsImplementationKnown());

    const uint32_t attemptsBefore = g_ReflexLimiter.TestGetNvapiResolutionAttemptsForUnitTest();
    EXPECT_FALSE(g_ReflexLimiter.Init()) << "no device has said whose it is yet";
    g_ReflexLimiter.EnsureNvApiQueryInterfaceInterception();
    ASSERT_TRUE(g_ReflexLimiter.TestIsQueryInterfaceInterceptionPendingForUnitTest());

    // Not a name, no answer: no fact to record, nothing resolved, and no native path suppressed
    // on no evidence either.
    g_ReflexLimiter.NoteVulkanInstanceEngineName(nullptr);
    g_ReflexLimiter.NoteVulkanInstanceEngineName("");
    EXPECT_FALSE(g_ReflexLimiter.IsImplementationKnown());
    EXPECT_FALSE(g_ReflexLimiter.IsTranslationWrapperSuppressed());
    EXPECT_EQ(g_ReflexLimiter.TestGetNvapiResolutionAttemptsForUnitTest(), attemptsBefore)
        << "an unnamed instance must not resolve NvAPI";
    EXPECT_TRUE(g_ReflexLimiter.TestIsQueryInterfaceInterceptionPendingForUnitTest());

    // A Vulkan-native game names its own engine, and the deferred work runs when the layer reads
    // it instead of waiting for a Direct3D present path that never comes.
    NoteApplicationEngineNameForNativeLowLatency("MyNativeVulkanGame");
    EXPECT_EQ(g_ReflexLimiter.GetImplementation(), Implementation::kNative);
    EXPECT_GT(g_ReflexLimiter.TestGetNvapiResolutionAttemptsForUnitTest(), attemptsBefore)
        << "the deferred Init() is served by the engine name alone";
    EXPECT_FALSE(g_ReflexLimiter.TestIsQueryInterfaceInterceptionPendingForUnitTest())
        << "the requested interception is installed, not left pending forever";

    // And a translation layer's name answers the other way, latched.
    NoteApplicationEngineNameForNativeLowLatency("dxvk");
    EXPECT_TRUE(g_ReflexLimiter.IsTranslationWrapperSuppressed());
    g_ReflexLimiter.TestResetImplementationForUnitTest();
}

// A device the probe cannot judge leaves the fact unknown and is asked again: a failed
// resolution must never be cached as "native".
TEST_F(ReflexTranslationWrapperTest, AnUnjudgeableDeviceLeavesTheFactUnknown) {
    g_ReflexLimiter.TestClearImplementationFactForUnitTest();
    g_ReflexLimiter.SetDevice(reinterpret_cast<IUnknown*>(0x9999));
    EXPECT_EQ(g_ReflexLimiter.GetImplementation(), Implementation::kUnknown)
        << "an object the probe cannot read says nothing";
    g_ReflexLimiter.TestNoteD3D11ImplementationPathForUnitTest(nullptr);
    EXPECT_EQ(g_ReflexLimiter.GetImplementation(), Implementation::kUnknown)
        << "an unreadable path is not an answer";

    // Once the probe can answer, the fact is recorded: nothing was cached from the failure.
    g_ReflexLimiter.TestNoteD3D11ImplementationPathForUnitTest(kReplacementD3D11Path);
    EXPECT_EQ(g_ReflexLimiter.GetImplementation(), Implementation::kTranslationWrapper);
}

// The regression this fact exists for: a device implemented by something other than a
// replacement d3d11.dll keeps native low-latency pacing, whatever the process maps.
TEST_F(ReflexTranslationWrapperTest, NativeDeviceKeepsNativeLowLatency) {
    g_ReflexLimiter.SetDevice(ForeignImplementationDevice());
    ASSERT_EQ(g_ReflexLimiter.GetImplementation(), Implementation::kNative);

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
// replacement implementation must still be gated; a native device seen afterwards must not
// reopen what the replacement forbade.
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

    g_ReflexLimiter.TestNoteD3D11ImplementationPathForUnitTest(SystemDllPath("d3d11.dll").c_str());
    EXPECT_TRUE(g_ReflexLimiter.IsTranslationWrapperSuppressed()) << "the latch stays sticky";
    EXPECT_FALSE(g_ReflexLimiter.IsAvailable());
}

// A genuine native Vulkan game with a real Reflex interposer keeps its pacing; a game a
// D3D->Vulkan translation layer presents keeps only the low-latency consumer it owns itself, and the
// engine name is the fact the layer answers with.
TEST(ReflexTranslationWrapperVulkanTest, EngineNameDecidesTheVulkanNativePath) {
    g_ReflexLimiter.TestResetImplementationForUnitTest();
    NoteApplicationEngineNameForNativeLowLatency("MyNativeVulkanGame");
    ASSERT_FALSE(g_ReflexLimiter.IsTranslationWrapperSuppressed());

    DeviceDispatch dispatch{};
    dispatch.fp_vkSetLatencySleepModeNV = &RecordingSetLatencySleepMode;
    dispatch.fp_vkWaitSemaphores = &RecordingWaitSemaphores;
    g_setLatencySleepModeCalls = 0;
    g_latencySleepModeInfo = {};
    ResetNvApiVulkanRecorder();

    // The application's own calls, as dxvk-nvapi makes them.
    VkLatencySleepModeInfoNV gameMode{};
    gameMode.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV;
    gameMode.lowLatencyMode = VK_TRUE;
    VkLatencySleepInfoNV sleepInfo{};
    sleepInfo.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_INFO_NV;

    VulkanReflexLimiter limiter;
    limiter.SetDevice(FakeVkDevice(), &dispatch);
    ASSERT_EQ(limiter.InterceptSetSleepMode(FakeVkDevice(), FakeSwapchain(), &gameMode,
                                            &RecordingSetLatencySleepMode),
              VK_SUCCESS);
    ASSERT_EQ(g_setLatencySleepModeCalls, 1) << "the game's own mode reaches the driver";
    ASSERT_EQ(limiter.InterceptSleep(FakeVkDevice(), FakeSwapchain(), &sleepInfo, &RecordingLatencySleep),
              VK_SUCCESS);

    EXPECT_TRUE(limiter.SetTargetFps(60)) << "a native Vulkan game keeps driver pacing";
    ASSERT_EQ(g_setLatencySleepModeCalls, 2);
    // VK_NV_low_latency2 wants the nearest whole microsecond; the D3D push floors.
    EXPECT_EQ(g_latencySleepModeInfo.minimumIntervalUs, 16667u);

    int64_t waitUs = 1;
    EXPECT_TRUE(limiter.Sleep(&waitUs)) << "the game owns the sleep; CE only keeps its interval";
    EXPECT_EQ(waitUs, 0);

    // The state the fact has to shut afterwards: a limiter with no game-owned evidence paces through
    // CE's own NvAPI Vulkan context while the name is native, and it still holds that context when
    // the fact flips.
    VulkanReflexLimiter ownStateLimiter;
    ownStateLimiter.SetDevice(FakeVkDevice(), &dispatch);
    InstallNvApiVulkanRecorder(ownStateLimiter);
    ASSERT_TRUE(ownStateLimiter.IsAvailable()) << "a native Vulkan game may use CE's own context";
    ASSERT_TRUE(ownStateLimiter.SetTargetFps(60));
    ASSERT_EQ(g_nvApiVulkanInitCalls, 1);
    ASSERT_EQ(g_nvApiVulkanSetSleepModeCalls, 1);

    NoteApplicationEngineNameForNativeLowLatency("vkd3d");
    ASSERT_TRUE(g_ReflexLimiter.IsTranslationWrapperSuppressed());

    // The limiter that already pushed an interval keeps pacing under the fact: its interval and its
    // restore both address the application's own VkSwapchainKHR, so no NvAPI Vulkan state is
    // involved in either direction.
    EXPECT_TRUE(limiter.IsAvailable()) << "the game-owned VK_NV_low_latency2 consumer is real";
    EXPECT_TRUE(limiter.IsGameActive());
    ASSERT_TRUE(limiter.SetTargetFps(30)) << "pacing continues through the game's own swapchain";
    ASSERT_EQ(g_setLatencySleepModeCalls, 3);
    EXPECT_EQ(g_latencySleepModeInfo.minimumIntervalUs, 33333u);
    EXPECT_TRUE(limiter.Sleep(&waitUs)) << "still the game's own sleep";
    EXPECT_EQ(waitUs, 0);
    limiter.Clear();
    ASSERT_EQ(g_setLatencySleepModeCalls, 4) << "the clear restores the application's own mode";
    EXPECT_EQ(g_latencySleepModeInfo.lowLatencyMode, VK_TRUE);
    EXPECT_EQ(g_latencySleepModeInfo.minimumIntervalUs, 0u) << "the game's own interval is back";

    // The own context this process was allowed to create is what the fact shuts, and this limiter
    // still holds it: with the gate dropped, IsAvailable reports it as usable and SetTargetFps,
    // Sleep and Clear reach NvAPI's Vulkan entry points.
    EXPECT_FALSE(ownStateLimiter.IsAvailable());
    EXPECT_FALSE(ownStateLimiter.IsGameActive());
    EXPECT_FALSE(ownStateLimiter.SetTargetFps(30));
    EXPECT_FALSE(ownStateLimiter.Sleep(&waitUs));
    EXPECT_EQ(waitUs, 0);
    EXPECT_EQ(g_nvApiVulkanSleepCalls, 0) << "and neither is NvAPI's Vulkan Sleep";
    ownStateLimiter.Clear();
    EXPECT_EQ(g_nvApiVulkanSetSleepModeCalls, 1) << "the clear never reaches NvAPI's Vulkan SetSleepMode";
    ownStateLimiter.ShutdownDevice(FakeVkDevice());
    EXPECT_EQ(g_nvApiVulkanDestroyCalls, 1) << "the context it created is still destroyed";

    g_ReflexLimiter.TestResetImplementationForUnitTest();
}

// dxvk-nvapi translates the game's own NvAPI_D3D_SetSleepMode/NvAPI_D3D_Sleep into
// vkSetLatencySleepModeNV/vkLatencySleepNV on the application's VkDevice, and those calls pass
// through this layer: the Vulkan consumer of that low-latency state exists even when the engine
// name is vkd3d. Only CE's own NvAPI Vulkan state may be gated, so the frame limiter has to pace
// through the game-owned path instead of falling back to its timer.
TEST(ReflexTranslationWrapperVulkanTest, TranslationEngineNameKeepsTheGameOwnedLowLatencyPath) {
    g_ReflexLimiter.TestResetImplementationForUnitTest();
    ResetSetSleepModeRecorder();
    NoteApplicationEngineNameForNativeLowLatency("vkd3d");
    ASSERT_TRUE(g_ReflexLimiter.IsTranslationWrapperSuppressed());

    DeviceDispatch dispatch{};
    dispatch.fp_vkSetLatencySleepModeNV = &RecordingSetLatencySleepMode;
    dispatch.fp_vkLatencySleepNV = &RecordingLatencySleep;
    dispatch.fp_vkWaitSemaphores = &RecordingWaitSemaphores;
    g_setLatencySleepModeCalls = 0;
    g_latencySleepModeInfo = {};

    VulkanReflexLimiter limiter;
    limiter.SetDevice(FakeVkDevice(), &dispatch);

    // The application's own calls, as dxvk-nvapi makes them.
    VkLatencySleepModeInfoNV gameMode{};
    gameMode.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV;
    gameMode.lowLatencyMode = VK_TRUE;
    gameMode.minimumIntervalUs = 0;
    ASSERT_EQ(limiter.InterceptSetSleepMode(FakeVkDevice(), FakeSwapchain(), &gameMode, &RecordingSetLatencySleepMode),
              VK_SUCCESS);
    ASSERT_EQ(g_setLatencySleepModeCalls, 1) << "the game's own mode reaches the driver";
    VkLatencySleepInfoNV sleepInfo{};
    sleepInfo.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_INFO_NV;
    ASSERT_EQ(limiter.InterceptSleep(FakeVkDevice(), FakeSwapchain(), &sleepInfo, &RecordingLatencySleep), VK_SUCCESS);

    EXPECT_TRUE(limiter.IsAvailable()) << "the game-owned VK_NV_low_latency2 consumer is real";
    EXPECT_TRUE(limiter.IsGameActive()) << "CE has a game-owned low-latency path to pace through";
    ASSERT_TRUE(limiter.SetTargetFps(60));
    ASSERT_EQ(g_setLatencySleepModeCalls, 2);
    EXPECT_EQ(g_latencySleepModeInfo.lowLatencyMode, VK_TRUE);
    EXPECT_EQ(g_latencySleepModeInfo.minimumIntervalUs, 16667u) << "the interval goes to the game's own call";

    int64_t waitUs = 1;
    EXPECT_TRUE(limiter.Sleep(&waitUs)) << "the game owns the sleep; CE only keeps its interval";
    EXPECT_EQ(waitUs, 0);

    // Nothing CE-owned ran. A limiter without game-owned evidence is the only other way to
    // true/success here, and with the NvAPI Vulkan entry points recorded a gate that let it through
    // shows up as a call instead of a quiet false. The Direct3D recorder cannot see this path at all
    // - only ReflexLimiter's own forwards increment it - so nothing here asserts on it.
    VulkanReflexLimiter withoutGameOwnedEvidence;
    withoutGameOwnedEvidence.SetDevice(reinterpret_cast<VkDevice>(0x4321), &dispatch);
    InstallNvApiVulkanRecorder(withoutGameOwnedEvidence);
    ResetNvApiVulkanRecorder();
    EXPECT_FALSE(withoutGameOwnedEvidence.IsAvailable());
    EXPECT_FALSE(withoutGameOwnedEvidence.IsGameActive());
    EXPECT_FALSE(withoutGameOwnedEvidence.SetTargetFps(60));
    EXPECT_FALSE(withoutGameOwnedEvidence.Sleep(&waitUs));
    withoutGameOwnedEvidence.Clear();
    EXPECT_EQ(g_nvApiVulkanInitCalls, 0)
        << "CE's own NvAPI Vulkan context is never created in a translated process";
    EXPECT_EQ(g_nvApiVulkanSetSleepModeCalls, 0) << "and NvAPI's Vulkan SetSleepMode is never called";

    // Clearing restores the game's own mode instead of destroying what it never created.
    limiter.Clear();
    ASSERT_EQ(g_setLatencySleepModeCalls, 3);
    EXPECT_EQ(g_latencySleepModeInfo.minimumIntervalUs, 0u) << "the game's own interval is back";

    g_ReflexLimiter.TestResetImplementationForUnitTest();
}

// The application destroys a swapchain whenever it wants, and the layer retires its own
// per-swapchain state at that moment (Capture_vkDestroySwapchainKHR). The limiter's record of the
// game-owned VK_NV_low_latency2 mode belongs to that handle - Clear() restores the mode through it -
// so it has to go with the swapchain instead of outliving it. A device destroy is the other teardown
// order, and there the application need not have destroyed its swapchain at all.
TEST(ReflexTranslationWrapperVulkanTest, ADestroyedSwapchainIsNeverRestoredThrough) {
    g_ReflexLimiter.TestResetImplementationForUnitTest();

    DeviceDispatch dispatch{};
    dispatch.fp_vkSetLatencySleepModeNV = &RecordingSetLatencySleepMode;
    dispatch.fp_vkWaitSemaphores = &RecordingWaitSemaphores;
    g_setLatencySleepModeCalls = 0;
    g_latencySleepModeInfo = {};

    VkLatencySleepModeInfoNV gameMode{};
    gameMode.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV;
    gameMode.lowLatencyMode = VK_TRUE;
    VkLatencySleepInfoNV sleepInfo{};
    sleepInfo.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_INFO_NV;
    const VkSwapchainKHR otherSwapchain = reinterpret_cast<VkSwapchainKHR>(0x9abc);

    VulkanReflexLimiter limiter;
    limiter.SetDevice(FakeVkDevice(), &dispatch);

    ASSERT_EQ(limiter.InterceptSetSleepMode(FakeVkDevice(), FakeSwapchain(), &gameMode,
                                            &RecordingSetLatencySleepMode),
              VK_SUCCESS);
    ASSERT_EQ(limiter.InterceptSleep(FakeVkDevice(), FakeSwapchain(), &sleepInfo, &RecordingLatencySleep),
              VK_SUCCESS);
    ASSERT_TRUE(limiter.SetTargetFps(60));
    ASSERT_EQ(g_setLatencySleepModeCalls, 2);
    ASSERT_EQ(g_latencySleepModeInfo.minimumIntervalUs, 16667u);

    // Another device, or another swapchain: none of this record may be forgotten.
    limiter.ForgetSwapchain(reinterpret_cast<VkDevice>(0x4321), FakeSwapchain());
    limiter.ForgetSwapchain(FakeVkDevice(), otherSwapchain);
    limiter.Clear();
    ASSERT_EQ(g_setLatencySleepModeCalls, 3) << "a live swapchain is still restored";
    EXPECT_EQ(g_latencySleepModeInfo.minimumIntervalUs, 0u);

    // The swapchain the record belongs to is destroyed: the layer forwarded that destroy, so the
    // restore may not address the handle any more.
    ASSERT_EQ(limiter.InterceptSetSleepMode(FakeVkDevice(), FakeSwapchain(), &gameMode,
                                            &RecordingSetLatencySleepMode),
              VK_SUCCESS);
    ASSERT_EQ(limiter.InterceptSleep(FakeVkDevice(), FakeSwapchain(), &sleepInfo, &RecordingLatencySleep),
              VK_SUCCESS);
    ASSERT_TRUE(limiter.SetTargetFps(60));
    ASSERT_EQ(g_setLatencySleepModeCalls, 5);
    limiter.ForgetSwapchain(FakeVkDevice(), FakeSwapchain());
    limiter.Clear();
    EXPECT_EQ(g_setLatencySleepModeCalls, 5) << "the destroy went through the layer; nothing may address it";

    // The other teardown order: the device goes and this swapchain was never destroyed explicitly.
    ASSERT_EQ(limiter.InterceptSetSleepMode(FakeVkDevice(), FakeSwapchain(), &gameMode,
                                            &RecordingSetLatencySleepMode),
              VK_SUCCESS);
    ASSERT_EQ(limiter.InterceptSleep(FakeVkDevice(), FakeSwapchain(), &sleepInfo, &RecordingLatencySleep),
              VK_SUCCESS);
    ASSERT_TRUE(limiter.SetTargetFps(60));
    ASSERT_EQ(g_setLatencySleepModeCalls, 7);
    limiter.ShutdownDevice(FakeVkDevice());
    EXPECT_EQ(g_setLatencySleepModeCalls, 7) << "device teardown drops the record before it restores";
}

// The fact follows the implementation alone: which frame-generation runtime is active must
// not change it in either direction.
TEST_F(ReflexTranslationWrapperTest, GateIgnoresTheActiveFrameGenerationRuntime) {
    auto outcome = [](bool replacedImplementation) {
        g_ReflexLimiter.TestClearImplementationFactForUnitTest();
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
