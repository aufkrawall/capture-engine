#include <gtest/gtest.h>
#include <windows.h>

#include <memory>
#include <string>
#include <vector>

#include "hook/pacing/reflex_limiter.h"
#include "source_fragment_reader.h"

// D3D11 device creation runs for every device a process makes, and side devices are routine: a
// feature probe, a video decoder, a second adapter. The creation hook has to report each of them,
// because "whose device is this" decides whether native low-latency pacing may be used at all and
// the limiter defers NvAPI resolution until a device answers - that answer must exist before the
// first frame, not after the first framed Apply().
//
// What it must not do is take the device over. Taking it over made the last device created the one
// NvAPI paces, and because the limiter holds no reference, a device the game had already released
// could be handed to NvAPI_D3D_SetSleepMode/NvAPI_D3D_Sleep. Reporting the implementation
// (ProbeDeviceImplementation) and supplying the pacing device (SetDevice) are two different
// hand-overs: the creation hook makes the first one for every device, and the DXGI limiter stage makes
// the second, on every present that reaches the limiter, for the device the active swapchain presents
// on.
namespace {

using Implementation = ReflexLimiter::Implementation;

NV_SET_SLEEP_MODE_PARAMS g_setSleepModeParams{};
IUnknown* g_setSleepModeDevice = nullptr;
int g_setSleepModeCalls = 0;

// A COM object whose vtable entry lives in this test binary, so the probe resolves a module that is
// not a replacement d3d11.dll: the native answer, through the real vtable resolution.
void ForeignImplementationQueryInterface() {}

IUnknown* NativeDevice() {
    struct DeviceObject {
        void** vtable;
    };
    static void* vtableEntry = reinterpret_cast<void*>(&ForeignImplementationQueryInterface);
    // One address per call: the probe answers once per device, so a reused address would hide the
    // answer a fresh device still owes.
    static std::vector<std::unique_ptr<DeviceObject>> devices;
    devices.push_back(std::make_unique<DeviceObject>(DeviceObject{&vtableEntry}));
    return reinterpret_cast<IUnknown*>(devices.back().get());
}

NvAPI_Status __cdecl RecordingSetSleepMode(IUnknown* device, NV_SET_SLEEP_MODE_PARAMS* params) {
    g_setSleepModeDevice = device;
    if (params) {
        g_setSleepModeParams = *params;
    }
    ++g_setSleepModeCalls;
    return NVAPI_OK;
}

void ResetRecorder() {
    g_setSleepModeDevice = nullptr;
    g_setSleepModeParams = {};
    g_setSleepModeCalls = 0;
}

class ReflexDeviceOwnershipTest : public ::testing::Test {
protected:
    void SetUp() override {
        g_ReflexLimiter.TestResetImplementationForUnitTest();
        ResetRecorder();
    }

    void TearDown() override {
        g_ReflexLimiter.Shutdown();
        g_ReflexLimiter.TestResetImplementationForUnitTest();
    }

    // A resolved driver behind a limiter that has no device yet: the stub is what a push reaches,
    // and only the presenting path's SetDevice may give it one to pace.
    static void InstallStubWithoutDevice() {
        g_ReflexLimiter.TestInstallSetSleepModeForUnitTest(&RecordingSetSleepMode, nullptr);
        ResetRecorder();
    }
};

// The Direct3D 11 hook is one logical unit of sibling files, so a source rule has to name the
// function it is about: device creation and the present path live in different ones.
std::string FunctionBody(const std::string& source, const std::string& signature, const std::string& nextSignature) {
    const size_t begin = source.find(signature);
    if (begin == std::string::npos)
        return {};
    const size_t end = source.find(nextSignature, begin + signature.size());
    return source.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
}

std::string ReadD3D11HookUnit() {
    return ce::test_source::ReadLogicalSource(ce::test_source::FindSource("hook", "dx11_hook.cpp"));
}

// The stage every present that reaches the limiter passes through, whichever route it took to get
// there and whether or not anything is drawn on the frame.
std::string ReadLimiterStageUnit() {
    return ce::test_source::ReadLogicalSource(ce::test_source::FindSource("hook", "dxgi_limiter_stage.cpp"));
}

size_t CountOccurrences(const std::string& source, const std::string& needle) {
    size_t count = 0;
    for (size_t at = source.find(needle); at != std::string::npos; at = source.find(needle, at + needle.size()))
        ++count;
    return count;
}

// What a creation hook may do, and all it may do: the fact is settled, no device is paced.
TEST_F(ReflexDeviceOwnershipTest, ProbingADeviceSettlesTheImplementationWithoutPacingIt) {
    // The same driver stub the other cases install, minus its "native" verdict: this case is about what
    // a probe leaves behind, so the fact has to start unknown. Without the stub, origSetSleepMode_ is
    // null, PushFpsLimit answers false at its missing-pointer guard whatever lastDevice_ holds and the
    // recorder is unreachable - the assertions below would then hold for the wrong reason.
    InstallStubWithoutDevice();
    g_ReflexLimiter.TestClearImplementationFactForUnitTest();
    ASSERT_EQ(g_ReflexLimiter.GetImplementation(), Implementation::kUnknown);
    ASSERT_FALSE(g_ReflexLimiter.HasDevice());
    // An interval there is something to push, so a probe that took the device over would be caught.
    g_ReflexLimiter.SetTargetFps(60);
    ASSERT_EQ(g_ReflexLimiter.GetTargetIntervalUs(), 16666u);

    g_ReflexLimiter.ProbeDeviceImplementation(NativeDevice());

    EXPECT_EQ(g_ReflexLimiter.GetImplementation(), Implementation::kNative)
        << "a creation hook still has to tell the limiter whose device it is before the first frame";
    EXPECT_FALSE(g_ReflexLimiter.HasDevice()) << "a probed device is not a device NvAPI may pace";
    EXPECT_FALSE(g_ReflexLimiter.IsActive());
    EXPECT_FALSE(g_ReflexLimiter.PushFpsLimit()) << "nothing may be pushed at a device that was only probed";
    EXPECT_EQ(g_setSleepModeCalls, 0) << "NvAPI_D3D_SetSleepMode must not see a probed device";

    g_ReflexLimiter.ProbeDeviceImplementation(nullptr);
    EXPECT_FALSE(g_ReflexLimiter.HasDevice()) << "a creation path may report no device at all";
}

// The presenting path keeps both halves of the old hand-over: it publishes the pacing device.
TEST_F(ReflexDeviceOwnershipTest, SetDeviceStillPublishesThePacingDevice) {
    InstallStubWithoutDevice();
    ASSERT_FALSE(g_ReflexLimiter.HasDevice());

    IUnknown* presenting = NativeDevice();
    g_ReflexLimiter.SetDevice(presenting);

    EXPECT_TRUE(g_ReflexLimiter.HasDevice()) << "the presenting path supplies the device NvAPI paces";
    g_ReflexLimiter.SetTargetFps(60);
    ASSERT_TRUE(g_ReflexLimiter.PushFpsLimit());
    ASSERT_EQ(g_setSleepModeCalls, 1);
    EXPECT_EQ(g_setSleepModeDevice, presenting) << "the push has to pace the presenting path's device";
    EXPECT_EQ(g_setSleepModeParams.minimumIntervalUs, 16666u);

    // Every later frame presents on the same swapchain and hands the same device over again. That
    // has to stay a store: no rearm, no second push of an interval the driver already holds.
    g_ReflexLimiter.SetDevice(presenting);
    EXPECT_TRUE(g_ReflexLimiter.PushFpsLimit());
    EXPECT_EQ(g_setSleepModeCalls, 1) << "a repeated same-device hand-over must not re-push the interval";
    g_ReflexLimiter.SetTargetFps(30);
    ASSERT_TRUE(g_ReflexLimiter.PushFpsLimit());
    EXPECT_EQ(g_setSleepModeDevice, presenting) << "a retarget stays on the device the swapchain presents on";
    EXPECT_EQ(g_setSleepModeCalls, 2);
}

// A side device probed after the presenting path supplied its own must leave the paced device
// alone: the game may already have released it by the time the next frame is pushed.
TEST_F(ReflexDeviceOwnershipTest, AProbedSideDeviceDoesNotReplaceThePacingDevice) {
    InstallStubWithoutDevice();
    IUnknown* presenting = NativeDevice();
    g_ReflexLimiter.SetDevice(presenting);
    g_ReflexLimiter.SetTargetFps(60);
    ASSERT_TRUE(g_ReflexLimiter.PushFpsLimit());
    ASSERT_EQ(g_setSleepModeDevice, presenting);

    g_ReflexLimiter.ProbeDeviceImplementation(NativeDevice());

    EXPECT_EQ(g_ReflexLimiter.GetImplementation(), Implementation::kNative);
    EXPECT_TRUE(g_ReflexLimiter.HasDevice()) << "the presenting path's device stays the paced one";
    g_ReflexLimiter.SetTargetFps(30);  // a new interval, so the next push reaches the driver again
    ASSERT_TRUE(g_ReflexLimiter.PushFpsLimit());
    EXPECT_EQ(g_setSleepModeDevice, presenting) << "a side device must never be the device NvAPI paces";
}

// The probe answers once per device pointer, so the seam that lets a suite prove both sides of the
// fact has to forget that answer as well - otherwise the second test to hand over one fake device
// inherits the first one's silence instead of the answer a fresh process would give.
TEST_F(ReflexDeviceOwnershipTest, ResettingTheSeamForgetsWhichDeviceWasProbed) {
    IUnknown* shared = NativeDevice();
    g_ReflexLimiter.ProbeDeviceImplementation(shared);
    ASSERT_EQ(g_ReflexLimiter.GetImplementation(), Implementation::kNative);

    g_ReflexLimiter.TestResetImplementationForUnitTest();
    ASSERT_EQ(g_ReflexLimiter.GetImplementation(), Implementation::kUnknown) << "the reset reopens the fact";

    g_ReflexLimiter.ProbeDeviceImplementation(shared);
    EXPECT_EQ(g_ReflexLimiter.GetImplementation(), Implementation::kNative)
        << "the same device still owes its implementation after a reset; a cached probe would hide it";
}

}  // namespace

// The supply half of the hand-over, and where it has to live: the stage every present that reaches the
// limiter runs, immediately before it paces the frame, resolving the device from the swapchain in front
// of that present. Asking for an ID3D11Device is the whole of the Direct3D 11 scoping - a Direct3D 12
// swapchain's device is a command queue and a Direct3D 10 device does not answer the query at all.
TEST(ReflexDeviceOwnershipSourceTest, TheLimiterStageSuppliesThePresentingDeviceBeforeItPaces) {
    const std::string source = ReadLimiterStageUnit();
    ASSERT_FALSE(source.empty()) << "the DXGI limiter stage is where every present that reaches the limiter is paced";
    const std::string stage =
        FunctionBody(source, "void ApplyFpsLimiterStage(", "void ApplyFpsLimiterAtPresentInterposerInput");
    ASSERT_FALSE(stage.empty());

    const size_t resolved = stage.find("ID3D11Device* presentingDevice = nullptr;");
    const size_t fromSwapChain = stage.find("pSwapChain->GetDevice(IID_PPV_ARGS(&presentingDevice))");
    const size_t supplied = stage.find("g_ReflexLimiter.SetDevice(presentingDevice)");
    const size_t released = stage.find("presentingDevice->Release();");
    const size_t applied = stage.find("g_SharedFpsLimiter.Apply(");
    ASSERT_NE(resolved, std::string::npos)
        << "the device has to be resolved as a Direct3D 11 device: that query is what keeps a Direct3D 12 "
           "command queue and a Direct3D 10 device out of NvAPI_D3D_SetSleepMode";
    ASSERT_NE(fromSwapChain, std::string::npos) << "the device is the one the presenting swapchain reports";
    ASSERT_NE(supplied, std::string::npos)
        << "nothing else on the presenting path supplies the pacing device; without this a game that never "
           "calls NvAPI_D3D_SetSleepMode itself gets no native pacing at all";
    ASSERT_NE(released, std::string::npos) << "GetDevice added a reference the stage does not keep";
    ASSERT_NE(applied, std::string::npos);
    EXPECT_LT(fromSwapChain, supplied) << "the supplied device is the one the swapchain has just reported";
    EXPECT_LT(resolved, supplied);
    EXPECT_LT(supplied, released) << "the limiter stores a pointer, so the reference is released after the call";
    EXPECT_LT(supplied, applied) << "the device is supplied before the frame is paced, not after the wait";
    EXPECT_EQ(stage.find("ID3D10Device"), std::string::npos)
        << "a Direct3D 10 device must never be handed over: NvAPI_D3D_SetSleepMode on one is not a valid call";
    EXPECT_EQ(stage.find("ID3D12"), std::string::npos)
        << "Direct3D 12 publishes its device where the device is created; its swapchain's device is a queue";
    EXPECT_EQ(CountOccurrences(source, "g_ReflexLimiter.SetDevice("), 1u)
        << "one supply site in this stage; a second one is a device taken over somewhere else in it";
}

// The supply cannot drift back behind a visibility gate. The D3D11 overlay draw hands over graphics-API
// identity, not pacing: it is reached only under `if (shouldDrawOverlay)`, so with CE's overlay hidden -
// the common configuration - or when another overlay owns the Present, a device supplied there is a
// device supplied only sometimes.
TEST(ReflexDeviceOwnershipSourceTest, TheDirect3D11OverlayPathDoesNotSupplyThePacingDevice) {
    const std::string source = ReadD3D11HookUnit();
    ASSERT_FALSE(source.empty());
    const std::string present =
        FunctionBody(source, "void DrawDX11Overlay(IDXGISwapChain* pSwapChain) {", "CEFlow_DX11OverlayApiLabel");
    ASSERT_FALSE(present.empty()) << "the D3D11 present path is where the pacing device used to be supplied";

    EXPECT_EQ(present.find("g_ReflexLimiter.SetDevice("), std::string::npos)
        << "pacing that depends on the overlay being drawn is pacing a hidden overlay silently removes";
    EXPECT_EQ(CountOccurrences(source, "g_ReflexLimiter.SetDevice("), 0u)
        << "no file of the D3D11 hook unit supplies the pacing device any more; the DXGI limiter stage does";
    EXPECT_NE(present.find("DX11Hook_RegisterDeviceIdentity(activeIdentityDevice"), std::string::npos)
        << "the identity device cache stays: it names the graphics API the overlay reports, which is not the "
           "device NvAPI paces";
}

// The report half, which stays where it is: every device the process creates is probed, and the
// creation hook never takes one over.
TEST(ReflexDeviceOwnershipSourceTest, TheD3D11CreationPathReportsWithoutTakingTheDeviceOver) {
    const std::string source = ReadD3D11HookUnit();
    ASSERT_FALSE(source.empty());
    const std::string creationStart =
        "void DX11Hook_RegisterDeviceIdentity(ID3D11Device* device, const char* evidence, bool newDevice) {";
    const std::string creation = FunctionBody(source, creationStart, "ClassifyD3D11ApiEvidenceCaller");
    ASSERT_FALSE(creation.empty()) << "the D3D11 creation hook is the only path every created device passes";

    EXPECT_NE(creation.find("g_ReflexLimiter.ProbeDeviceImplementation(device)"), std::string::npos)
        << "every D3D11 creation path has to keep reporting whose device it is";
    EXPECT_EQ(creation.find("g_ReflexLimiter.SetDevice"), std::string::npos)
        << "a device from a creation hook must never become the device NvAPI paces";
}
