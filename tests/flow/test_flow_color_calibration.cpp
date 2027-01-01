#include "tests/flow/flow_test_support.h"

#include "common/ipc/shared_defs.h"

#include <cstdint>

// [Graphics] keep_color_calibration against the real Windows exports. Every call names no display
// (null DC, zeroed kernel arguments), so Windows itself refuses it and the monitor's gamma is never
// touched: success can only come from the guard.
namespace {

using namespace ce::flow;
using SetRamp_t = BOOL(WINAPI*)(HDC, LPVOID);
using KmtGamma_t = LONG(APIENTRY*)(const void*);

struct GammaRoutes {
    SetRamp_t setRamp = nullptr;
    KmtGamma_t kmtSet = nullptr;
    KmtGamma_t kmtAdjust = nullptr;
};

GammaRoutes ResolveRoutes() {
    const HMODULE gdi32 = LoadLibraryExW(L"gdi32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    return {reinterpret_cast<SetRamp_t>(GetProcAddress(gdi32, "SetDeviceGammaRamp")),
            reinterpret_cast<KmtGamma_t>(GetProcAddress(gdi32, "D3DKMTSetGammaRamp")),
            reinterpret_cast<KmtGamma_t>(GetProcAddress(gdi32, "D3DKMTAdjustFullscreenGamma"))};
}

void ExpectAnswers(const GammaRoutes& routes, bool blocked, const char* when) {
    uint16_t ramp[3 * 256] = {};
    const uint64_t zeroedArguments[16] = {};
    EXPECT_EQ(routes.setRamp(nullptr, ramp) != FALSE, blocked) << when;
    EXPECT_EQ(routes.kmtSet(zeroedArguments) == 0, blocked) << when;
    EXPECT_EQ(routes.kmtAdjust(zeroedArguments) == 0, blocked) << when;
}

TEST(FlowColorCalibration, GammaWritesAreDroppedOnlyWhileTheOptionIsOn) {
    FlowGame game(CurrentTestName());
    const auto pump = reinterpret_cast<void (*)()>(
        GetProcAddress(GetModuleHandleW(L"capture_hook_x64.dll"), "CEFlow_PumpHookThread"));
    ASSERT_NE(pump, nullptr);
    ASSERT_NE(game.CaptureMemory(), nullptr);
    const GammaRoutes routes = ResolveRoutes();
    ASSERT_NE(routes.setRamp, nullptr);
    ASSERT_NE(routes.kmtSet, nullptr);
    ASSERT_NE(routes.kmtAdjust, nullptr);

    pump();
    ExpectAnswers(routes, false, "default: the game keeps its gamma");

    game.CaptureMemory()->graphicsConfig.keepColorCalibration = true;
    pump();
    ExpectAnswers(routes, true, "option on");

    game.CaptureMemory()->graphicsConfig.keepColorCalibration = false;
    pump();
    ExpectAnswers(routes, false, "option off again: the originals answer through the trampolines");
}

}  // namespace
