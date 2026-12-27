// Attaching to a DirectDraw game that is already running (hook/ddraw/ddraw_late_attach_policy.h) and the overlay panel
// that needs no look at the game's picture (hook/ddraw/ddraw_hook_overlay_panel.h).
#include "hook/ddraw/ddraw_hook_overlay_panel.h"
#include "hook/ddraw/ddraw_late_attach_policy.h"

#include <gtest/gtest.h>

#include <windows.h>

#include <cstdint>
#include <vector>

namespace {

using ce::ddraw_late_attach::Bootstrap;
using ce::ddraw_late_attach::Choose;
using ce::ddraw_late_attach::CompositeRoute;
using ce::ddraw_late_attach::Facts;
using Way = CompositeRoute::Way;

// Gothic II with a path-tracing mod, added to the list of games while it ran: the game's folder brings its own ddraw.dll
// and d3d9.dll, and DirectDrawCreateEx was called long ago.
Facts RunningGameWithAWrapper() {
    Facts facts;
    facts.higherLevelModule = true;
    facts.hadWindow = true;
    facts.programImportsDirectDraw = true;
    return facts;
}

TEST(DDrawLateAttachTest, ARunningGameIsHookedWithoutItsCreateCall) {
    // Revert: Wait, and with it no overlay until the game was restarted.
    EXPECT_EQ(Choose(RunningGameWithAWrapper()), Bootstrap::Probe);

    Facts starting = RunningGameWithAWrapper();
    starting.hadWindow = false;
    EXPECT_EQ(Choose(starting), Bootstrap::Wait) << "its own call is still to come and brings the object";
}

TEST(DDrawLateAttachTest, AGameThatDrawsWithDirect3D9IsLeftAlone) {
    Facts facts = RunningGameWithAWrapper();
    facts.higherLevelDevice = true;
    EXPECT_EQ(Choose(facts), Bootstrap::Wait);

    facts = RunningGameWithAWrapper();
    facts.programImportsHigherLevel = true;
    EXPECT_EQ(Choose(facts), Bootstrap::Wait) << "it only asked DirectDraw something";

    facts = RunningGameWithAWrapper();
    facts.programImportsDirectDraw = false;
    facts.systemRuntime = true;
    EXPECT_EQ(Choose(facts), Bootstrap::Wait) << "ddraw.dll and d3d9.dll came with some other library";
}

TEST(DDrawLateAttachTest, DevicesAreOnlyMadeInWindowsOwnRuntimeAndOnlyWithProofOfIt) {
    Facts facts = RunningGameWithAWrapper();
    facts.systemRuntime = true;
    EXPECT_EQ(Choose(facts), Bootstrap::Probe) << "it may draw with a d3d9.dll it loaded by hand";
    facts.legacyD3DLoaded = true;
    EXPECT_EQ(Choose(facts), Bootstrap::Full);
    facts.programImportsDirectDraw = false;
    EXPECT_EQ(Choose(facts), Bootstrap::Full) << "a game library can hold the import";
    facts.systemRuntime = false;
    EXPECT_EQ(Choose(facts), Bootstrap::Wait) << "a wrapper may start its renderer with the first device";
}

TEST(DDrawLateAttachTest, WithoutAHigherLevelModuleNothingChanges) {
    EXPECT_EQ(Choose(Facts{}), Bootstrap::Full);
    Facts facts;
    facts.higherLevelModule = true;
    facts.directDrawObserved = true;
    EXPECT_EQ(Choose(facts), Bootstrap::Full);
}

constexpr int64_t kGameUs = 20'000;

// Presentations that each take the overlay `costUs`, until the way changes or `count` is reached.
int Present(CompositeRoute& route, int count, int64_t costUs) {
    for (int i = 1; i <= count; ++i) {
        if (route.Observe(costUs, kGameUs + costUs))
            return i;
    }
    return 0;
}

TEST(DDrawCompositeRouteTest, LeavesBlendingWhenItWaitsForTheGpu) {
    CompositeRoute route;
    route.Configure(/*wrapper=*/true, /*lateAttach=*/true);
    EXPECT_EQ(Present(route, 100, 3'000), 0) << "3 of 23 ms are no wait for the GPU";
    EXPECT_FALSE(route.Observe(60'000, 80'000));
    EXPECT_FALSE(route.Observe(1'000, 21'000)) << "one slow picture is a loading screen";
    EXPECT_EQ(Present(route, 10, 60'000), 3);
    EXPECT_EQ(route.Current(), Way::Panel);
    EXPECT_EQ(Present(route, 100, 500), 0);
    EXPECT_EQ(route.Current(), Way::Panel);
}

TEST(DDrawCompositeRouteTest, WindowsOwnDirectDrawKeepsBlending) {
    CompositeRoute route;
    route.Configure(/*wrapper=*/false, /*lateAttach=*/true);
    EXPECT_EQ(Present(route, 100, 60'000), 0);
    EXPECT_EQ(route.Current(), Way::Blend);
}

TEST(DDrawCompositeRouteTest, NoCheapWayIsOffOnlyWhereARestartBringsOne) {
    CompositeRoute late;
    late.Configure(true, true);
    Present(late, 10, 60'000);
    EXPECT_EQ(Present(late, 10, 60'000), 3) << "the panel waits as well";
    EXPECT_EQ(late.Current(), Way::Off);
    EXPECT_EQ(Present(late, 100, 60'000), 0);

    CompositeRoute early;
    early.Configure(true, false);
    Present(early, 10, 60'000);
    ASSERT_EQ(early.Current(), Way::Panel);
    EXPECT_TRUE(early.PanelFailed());
    EXPECT_EQ(early.Current(), Way::Blend) << "the overlay stays, as it did before";
    EXPECT_EQ(Present(early, 100, 60'000), 0) << "and never goes back and forth";
    EXPECT_FALSE(early.PanelFailed());
}

// Windows' own DirectDraw, with nothing on the screen: the object, level and surface a late attach asks for as well.
class DDrawOverlayPanelTest : public ::testing::TestWithParam<int> {
protected:
    void SetUp() override {
        library_ = LoadLibraryW(L"ddraw.dll");
        ASSERT_NE(library_, nullptr);
        using Create = HRESULT(WINAPI*)(GUID*, void**, REFIID, IUnknown*);
        const auto create = reinterpret_cast<Create>(
            reinterpret_cast<void*>(GetProcAddress(library_, "DirectDrawCreateEx")));
        ASSERT_NE(create, nullptr);
        if (FAILED(create(nullptr, reinterpret_cast<void**>(&ddraw_), IID_IDirectDraw7, nullptr)))
            GTEST_SKIP() << "no DirectDraw in this session";
        ASSERT_EQ(ddraw_->SetCooperativeLevel(nullptr, DDSCL_NORMAL), DD_OK);
    }
    void TearDown() override {
        if (ddraw_)
            EXPECT_EQ(ddraw_->Release(), 0u) << "something still holds the game's DirectDraw object";
        if (library_)
            FreeLibrary(library_);
    }

    IDirectDrawSurface7* Picture(DWORD width, DWORD height) {
        DDSURFACEDESC2 desc = {};
        desc.dwSize = sizeof(desc);
        desc.dwFlags = DDSD_CAPS | DDSD_WIDTH | DDSD_HEIGHT | DDSD_PIXELFORMAT;
        desc.dwWidth = width;
        desc.dwHeight = height;
        desc.ddsCaps.dwCaps = DDSCAPS_OFFSCREENPLAIN | DDSCAPS_SYSTEMMEMORY;
        desc.ddpfPixelFormat.dwSize = sizeof(desc.ddpfPixelFormat);
        desc.ddpfPixelFormat.dwFlags = DDPF_RGB;
        desc.ddpfPixelFormat.dwRGBBitCount = GetParam() == 32 ? 32 : 16;
        desc.ddpfPixelFormat.dwRBitMask = GetParam() == 32 ? 0x00FF0000 : 0xF800;
        desc.ddpfPixelFormat.dwGBitMask = GetParam() == 32 ? 0x0000FF00 : 0x07E0;
        desc.ddpfPixelFormat.dwBBitMask = GetParam() == 32 ? 0x000000FF : 0x001F;
        IDirectDrawSurface7* surface = nullptr;
        EXPECT_EQ(ddraw_->CreateSurface(&desc, &surface, nullptr), DD_OK);
        if (surface) {
            DDBLTFX fill = {};
            fill.dwSize = sizeof(fill);
            fill.dwFillColor = kGamePicture;
            EXPECT_EQ(surface->Blt(nullptr, nullptr, nullptr, DDBLT_COLORFILL | DDBLT_WAIT, &fill), DD_OK);
        }
        return surface;
    }
    uint32_t PixelAt(IDirectDrawSurface7* surface, int x, int y) {
        DDSURFACEDESC2 locked = {};
        locked.dwSize = sizeof(locked);
        EXPECT_EQ(surface->Lock(nullptr, &locked, DDLOCK_WAIT | DDLOCK_READONLY, nullptr), DD_OK);
        const auto* row = static_cast<const uint8_t*>(locked.lpSurface) + static_cast<ptrdiff_t>(locked.lPitch) * y;
        const uint32_t pixel = GetParam() == 32 ? reinterpret_cast<const uint32_t*>(row)[x] & 0x00FFFFFFu
                                                : reinterpret_cast<const uint16_t*>(row)[x];
        surface->Unlock(nullptr);
        return pixel;
    }
    uint32_t Encoded(uint32_t color) const {
        return GetParam() == 32 ? color & 0x00FFFFFFu : ce::ddraw_present_policy::PackRgb565(color);
    }

    static constexpr DWORD kGamePicture = 0x1234;
    HMODULE library_ = nullptr;
    IDirectDraw7* ddraw_ = nullptr;
};

TEST_P(DDrawOverlayPanelTest, CopiesTheOverlayWithoutTouchingTheRest) {
    IDirectDrawSurface7* picture = Picture(64, 48);
    ASSERT_NE(picture, nullptr);
    {
        DDrawOverlayPanel panel;
        const ce::ddraw_present_policy::Rect region{8, 4, 24, 12};
        std::vector<uint32_t> sprite(16 * 8, 0u);
        sprite[0] = 0xFFFF0000u;
        ASSERT_TRUE(panel.Draw(picture, region, sprite, true, {}));
        EXPECT_EQ(PixelAt(picture, 8, 4), Encoded(0xFFFF0000u));
        const uint32_t background = PixelAt(picture, 9, 4);
        EXPECT_NE(background, kGamePicture) << "the panel is opaque";
        EXPECT_EQ(PixelAt(picture, 23, 11), background);
        EXPECT_EQ(PixelAt(picture, 24, 11), kGamePicture);
        EXPECT_EQ(PixelAt(picture, 8, 3), kGamePicture);

        sprite[0] = 0xFF00FF00u;
        ASSERT_TRUE(panel.Draw(picture, region, sprite, false, {}));
        EXPECT_EQ(PixelAt(picture, 8, 4), Encoded(0xFFFF0000u)) << "an unchanged overlay is not uploaded again";
        ASSERT_TRUE(panel.Draw(picture, region, sprite, true, {}));
        EXPECT_EQ(PixelAt(picture, 8, 4), Encoded(0xFF00FF00u));

        EXPECT_FALSE(panel.Draw(picture, {0, 0, 32, 8}, sprite, true, {})) << "a sprite of another size";
        EXPECT_FALSE(panel.Draw(nullptr, region, sprite, true, {}));
        const std::vector<uint32_t> wide(32 * 8, 0xFF0000FFu);
        ASSERT_TRUE(panel.Draw(picture, {0, 0, 32, 8}, wide, true, {}));
        EXPECT_EQ(PixelAt(picture, 31, 7), Encoded(0xFF0000FFu));
    }
    picture->Release();
}

INSTANTIATE_TEST_SUITE_P(Formats, DDrawOverlayPanelTest, ::testing::Values(32, 16));

}  // namespace
