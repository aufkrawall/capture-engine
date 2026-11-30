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
// hand-overs, and only the presenting path makes the second one.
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

// What a creation hook may do, and all it may do: the fact is settled, no device is paced.
TEST_F(ReflexDeviceOwnershipTest, ProbingADeviceSettlesTheImplementationWithoutPacingIt) {
    ASSERT_EQ(g_ReflexLimiter.GetImplementation(), Implementation::kUnknown);
    ASSERT_FALSE(g_ReflexLimiter.HasDevice());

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

}  // namespace

// The source rule behind both halves: the D3D11 creation path reports, and no D3D11 hook takes a
// device over. Read as the logical unit, so a sibling unit of the D3D11 hook cannot reintroduce it.
TEST(ReflexDeviceOwnershipSourceTest, TheD3D11CreationPathReportsWithoutTakingTheDeviceOver) {
    const std::string source = ce::test_source::ReadLogicalSource(
        ce::test_source::FindSource("hook", "dx11_hook.cpp"));
    ASSERT_FALSE(source.empty());
    EXPECT_NE(source.find("g_ReflexLimiter.ProbeDeviceImplementation(device)"), std::string::npos)
        << "every D3D11 creation path has to keep reporting whose device it is";
    EXPECT_EQ(source.find("g_ReflexLimiter.SetDevice"), std::string::npos)
        << "a device from a creation hook must never become the device NvAPI paces";
}
