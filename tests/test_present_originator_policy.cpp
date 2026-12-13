// Present provenance and frame-generation runtime module identity (hook/present/present_originator_policy.h,
// hook/overlay/overlay_compat_detail/module_table.h).
//
// Talos + OptiScaler with FGOutput=XeFG (session 20261023_183119): OptiScaler keeps libxess_fg.dll in its own
// "OptiScaler" folder, and that folder name matched CE's "optiscaler" overlay token. Both originator walks then
// skipped XeFG's frames as an overlay's: the swapchain XeFG created looked like Streamline's, the XeFG present
// on the game thread looked Streamline-originated (CE ran PostSL on it) and the one from XeFG's presenter thread
// looked like the application's own (ProcessFrame skipped it): the overlay was on 72 of 144 displayed frames.

#include <gtest/gtest.h>

#include <initializer_list>
#include <string>

#include "hook/overlay/overlay_compat.h"
#include "hook/present/present_originator_policy.h"

namespace {

using namespace ce::present_originator;
using namespace ce::overlay_compat;

constexpr const char* kSystemDirectory = "C:\\WINDOWS\\system32";
constexpr const char* kOptiScalerFolder = "H:\\Games\\Talos1\\Binaries\\Win64\\OptiScaler\\";

class PresentOriginatorPolicyTest : public ::testing::Test {
protected:
    void SetUp() override { ResetThirdPartyOverlayModuleCacheForTesting(); }
    void TearDown() override { ResetThirdPartyOverlayModuleCacheForTesting(); }
};

TEST_F(PresentOriginatorPolicyTest, XeFGModulesAreIdentifiedByBaseNameWhereverTheyLive) {
    EXPECT_TRUE(IsXeFGFrameGenerationModulePath("H:\\Games\\Talos1\\Binaries\\Win64\\OptiScaler\\libxess_fg.dll"));
    EXPECT_TRUE(IsXeFGFrameGenerationModulePath("D:\\Witcher 3\\bin\\x64_dx12\\LIBXESS_FG.DLL"));
    EXPECT_TRUE(IsXeFGFrameGenerationModulePath(L"D:\\Witcher 3\\bin\\x64_dx12\\libxess_fg.dll"));
    EXPECT_TRUE(IsXeFGFrameGenerationModulePath("libxess_fg.dll"));
    EXPECT_FALSE(IsXeFGFrameGenerationModulePath("D:\\game\\libxess.dll"));
    EXPECT_FALSE(IsXeFGFrameGenerationModulePath("D:\\game\\libxess_fg_loader.dll"));
    EXPECT_FALSE(IsXeFGFrameGenerationModulePath("D:\\libxess_fg.dll\\game.dll"));
    EXPECT_FALSE(IsXeFGFrameGenerationModulePath(static_cast<const char*>(nullptr)));

    EXPECT_TRUE(IsXeLLModulePath("D:\\game\\libxell.dll"));
    EXPECT_TRUE(IsXeLLModulePath(L"D:\\game\\LibXeLL.dll"));
    EXPECT_FALSE(IsXeLLModulePath("D:\\game\\libxess_fg.dll"));
    EXPECT_TRUE(IsXeSSUpscalerModulePath("D:\\game\\libxess.dll"));
    EXPECT_TRUE(IsXeSSUpscalerModulePath("D:\\game\\libxess_dx11.dll"));
    EXPECT_FALSE(IsXeSSUpscalerModulePath("D:\\game\\libxess_fg.dll"));
}

// The fix: the runtime's module identity wins over the folder token; OptiScaler's own module stays an overlay.
TEST_F(PresentOriginatorPolicyTest, ARuntimeModuleInOptiScalersFolderIsNotAnOverlay) {
    const std::string folder = kOptiScalerFolder;
    for (const char* runtime : {"libxess_fg.dll", "libxell.dll", "libxess.dll", "amd_fidelityfx_framegeneration_dx12.dll",
                                "amd_fidelityfx_dx12.dll", "streamline\\sl.interposer.dll", "streamline\\sl.common.dll",
                                "streamline\\sl.dlss_g.dll", "streamline\\sl.dlss.dll", "streamline\\nvngx_dlssg.dll"}) {
        const std::string path = folder + runtime;
        EXPECT_TRUE(IsFrameGenerationRuntimeModulePath(path.c_str())) << path;
        EXPECT_FALSE(IsThirdPartyOverlayModulePath(path.c_str())) << path;
        const std::wstring wide(path.begin(), path.end());
        EXPECT_FALSE(IsThirdPartyOverlayModulePath(wide.c_str())) << path;
    }
    EXPECT_TRUE(IsThirdPartyOverlayModulePath((folder + "OptiScaler.dll").c_str()));
    EXPECT_TRUE(IsThirdPartyOverlayModulePath((folder + "fakenvapi.dll").c_str()));
    EXPECT_TRUE(IsThirdPartyOverlayModulePath((folder + "streamline\\fakenvapi.dll").c_str()));
    EXPECT_TRUE(IsThirdPartyOverlayModulePath("C:\\Program Files (x86)\\Steam\\gameoverlayrenderer64.dll"));
    EXPECT_FALSE(IsFrameGenerationRuntimeModulePath("C:\\Program Files (x86)\\Steam\\gameoverlayrenderer64.dll"));
}

TEST_F(PresentOriginatorPolicyTest, OptiScalerHostedStreamlinePresentOriginatesInStreamlineBelowForeignChain) {
    const std::string slDlssg = std::string(kOptiScalerFolder) + "streamline\\sl.dlss_g.dll";
    const std::string slInterposer = std::string(kOptiScalerFolder) + "streamline\\sl.interposer.dll";
    const std::string optiProxy = "D:\\Games\\Title\\dxgi.dll";
    ASSERT_TRUE(PublishIdentifiedThirdPartyOverlayModulePath(optiProxy.c_str()));

    struct Frame {
        const char* path;
        bool captureEngine;
    } frames[] = {
        {"C:\\Program Files\\Capture Engine\\capture_hook_x64.dll", true},
        {"", false},
        {"C:\\WINDOWS\\SYSTEM32\\dxgi.dll", false},
        {"C:\\Program Files (x86)\\RivaTuner Statistics Server\\RTSSHooks64.dll", false},
        {slDlssg.c_str(), false},
        {slInterposer.c_str(), false},
        {optiProxy.c_str(), false},
        {"D:\\Games\\Title\\Game.exe", false},
    };
    FrameKind kinds[8] = {};
    for (int i = 0; i < 8; ++i) {
        kinds[i] = ClassifyFrame(frames[i].path, frames[i].captureEngine, kSystemDirectory);
    }
    EXPECT_EQ(kinds[3], FrameKind::kThirdPartyOverlay);
    EXPECT_EQ(kinds[4], FrameKind::kOther);
    const int originator = SelectOriginatorFrame(kinds, 8);
    ASSERT_EQ(originator, 4);
    EXPECT_EQ(ClassifyOriginatorModule(frames[originator].path, false), Originator::kStreamline);
}

TEST_F(PresentOriginatorPolicyTest, OnlyTheSystemsOwnCopiesAreDispatchModules) {
    EXPECT_TRUE(IsGraphicsDispatchModulePath("C:\\WINDOWS\\SYSTEM32\\dxgi.dll", kSystemDirectory));
    EXPECT_TRUE(IsGraphicsDispatchModulePath("c:\\windows\\system32\\D3D12.dll", kSystemDirectory));
    EXPECT_TRUE(IsGraphicsDispatchModulePath("C:/Windows/System32/d3d11.dll", "C:\\Windows\\System32\\"));
    // A game-folder proxy under a system name is code of its own (OptiScaler, a translation layer).
    EXPECT_FALSE(IsGraphicsDispatchModulePath("H:\\Games\\Talos1\\Binaries\\Win64\\dxgi.dll", kSystemDirectory));
    EXPECT_FALSE(IsGraphicsDispatchModulePath("C:\\WINDOWS\\system32\\sub\\dxgi.dll", kSystemDirectory));
    EXPECT_FALSE(IsGraphicsDispatchModulePath("dxgi.dll", kSystemDirectory));
    EXPECT_FALSE(IsGraphicsDispatchModulePath("C:\\WINDOWS\\SYSTEM32\\dxgi.dll", ""));
    EXPECT_FALSE(IsGraphicsDispatchModulePath("C:\\WINDOWS\\SYSTEM32\\kernel32.dll", kSystemDirectory));
    // The Agility SDK's runtime is Microsoft's own wherever it loads from.
    EXPECT_TRUE(IsGraphicsDispatchModulePath("H:\\Games\\Talos1\\Binaries\\Win64\\D3D12\\D3D12Core.dll",
                                             kSystemDirectory));
    EXPECT_TRUE(IsGraphicsDispatchModulePath("H:\\Games\\D3D12\\d3d12SDKLayers.dll", kSystemDirectory));
}

TEST_F(PresentOriginatorPolicyTest, OriginatorKindsAreResolvedFromTheModule) {
    EXPECT_EQ(ClassifyOriginatorModule("H:\\x\\OptiScaler\\libxess_fg.dll", false), Originator::kXeFG);
    // Exact identity first: even a module CE tracks as Streamline's cannot turn XeFG into Streamline.
    EXPECT_EQ(ClassifyOriginatorModule("H:\\x\\libxess_fg.dll", true), Originator::kXeFG);
    EXPECT_EQ(ClassifyOriginatorModule("C:\\npi\\sl\\sl.interposer.dll", false), Originator::kStreamline);
    EXPECT_EQ(ClassifyOriginatorModule("C:\\game\\renamed_runtime.dll", true), Originator::kStreamline);
    EXPECT_EQ(ClassifyOriginatorModule("C:\\game\\amd_fidelityfx_framegeneration_dx12.dll", false),
              Originator::kFFXFrameGeneration);
    EXPECT_EQ(ClassifyOriginatorModule(
                  "C:\\WINDOWS\\System32\\DriverStore\\FileRepository\\u0206168.inf_amd64_1fdbc918cb04eef5\\B026806\\amdxcffx64.dll",
                  false),
              Originator::kFFXFrameGeneration);
    EXPECT_EQ(ClassifyOriginatorModule(
                  "C:\\WINDOWS\\System32\\DriverStore\\FileRepository\\u0206168.inf_amd64_1fdbc918cb04eef5\\B026806\\amdxc64.dll",
                  false),
              Originator::kApplication);
    EXPECT_EQ(ClassifyOriginatorModule("C:\\WINDOWS\\System32\\NvPresent64.dll", false),
              Originator::kPresentInterposer);
    EXPECT_EQ(ClassifyOriginatorModule("C:\\game\\Talos1-Win64-Shipping.exe", false), Originator::kApplication);
    EXPECT_EQ(ClassifyOriginatorModule("", false), Originator::kUnresolved);
    EXPECT_STREQ(OriginatorName(Originator::kXeFG), "xefg");
    EXPECT_STREQ(OriginatorName(Originator::kUnresolved), "unresolved");
}

// The game-thread present of session 20261023_183119, frame by frame: CE, the system dxgi.dll, Steam's
// overlay, XeFG's proxy Present, OptiScaler's detour of it, Streamline's proxy, the game. The originator is
// XeFG, not Streamline.
TEST_F(PresentOriginatorPolicyTest, TheOptiScalerXeFGGameThreadPresentOriginatesInXeFG) {
    const std::string folder = kOptiScalerFolder;
    const std::string xefg = folder + "libxess_fg.dll";
    const std::string optiscaler = folder + "OptiScaler.dll";
    struct Frame {
        const char* path;
        bool captureEngine;
    } frames[] = {
        {"C:\\Program Files\\Capture Engine\\capture_hook_x64.dll", true},
        {"", false},
        {"C:\\WINDOWS\\SYSTEM32\\dxgi.dll", false},
        {"C:\\Program Files (x86)\\Steam\\gameoverlayrenderer64.dll", false},
        {xefg.c_str(), false},
        {optiscaler.c_str(), false},
        {"C:\\npi\\sl\\sl.interposer.dll", false},
        {"H:\\Games\\Talos1\\Binaries\\Win64\\Talos1-Win64-Shipping.exe", false},
    };
    FrameKind kinds[8] = {};
    for (int i = 0; i < 8; ++i) {
        kinds[i] = ClassifyFrame(frames[i].path, frames[i].captureEngine, kSystemDirectory);
    }
    EXPECT_EQ(kinds[0], FrameKind::kCaptureEngine);
    EXPECT_EQ(kinds[1], FrameKind::kNoImage);
    EXPECT_EQ(kinds[2], FrameKind::kGraphicsDispatch);
    EXPECT_EQ(kinds[3], FrameKind::kThirdPartyOverlay);
    EXPECT_EQ(kinds[5], FrameKind::kThirdPartyOverlay);
    const int originator = SelectOriginatorFrame(kinds, 8);
    ASSERT_EQ(originator, 4);
    EXPECT_EQ(ClassifyOriginatorModule(frames[originator].path, false), Originator::kXeFG);

    // The same stack before the fix skipped XeFG as an overlay and landed on Streamline.
    kinds[4] = FrameKind::kThirdPartyOverlay;
    EXPECT_EQ(SelectOriginatorFrame(kinds, 8), 6);
}

// A game-folder dxgi.dll proxy that no identity scan recognized presents as itself.
TEST_F(PresentOriginatorPolicyTest, AnUnidentifiedSameNamedProxyIsItsOwnOriginator) {
    const FrameKind kinds[] = {
        ClassifyFrame("C:\\WINDOWS\\SYSTEM32\\dxgi.dll", false, kSystemDirectory),
        ClassifyFrame("H:\\Games\\Game\\dxgi.dll", false, kSystemDirectory),
        ClassifyFrame("C:\\npi\\sl\\sl.interposer.dll", false, kSystemDirectory),
    };
    EXPECT_EQ(SelectOriginatorFrame(kinds, 3), 1);
    EXPECT_EQ(ClassifyOriginatorModule("H:\\Games\\Game\\dxgi.dll", false), Originator::kApplication);
    EXPECT_EQ(SelectOriginatorFrame(nullptr, 3), -1);
    const FrameKind none[] = {FrameKind::kCaptureEngine, FrameKind::kGraphicsDispatch};
    EXPECT_EQ(SelectOriginatorFrame(none, 2), -1);
}

TEST_F(PresentOriginatorPolicyTest, XeFGIsTrackedForLoaderFreePresenceButIsNoOverlay) {
    const int index = MatchKnownThirdPartyOverlayModuleIndex("LIBXESS_FG.dll");
    ASSERT_GE(index, 0);
    EXPECT_FALSE(kTrackedOverlayModules[index].overlay);
    EXPECT_FALSE(kTrackedOverlayModules[index].startupBlocking);
    EXPECT_FALSE(kTrackedOverlayModules[index].startupBlockingRender);
}

TEST_F(PresentOriginatorPolicyTest, TheUbisoftOverlayCallStackResolvesStreamlineOriginator) {
    const char* ubisoftOverlay = "C:\\Program Files (x86)\\Ubisoft\\Ubisoft Game Launcher\\overlay64.dll";
    const char* slDlssG = "C:\\Users\\User\\Programme\\npi\\sl\\sl.dlss_g.dll";
    const char* gameExe = "D:\\AFOP\\afop.exe";

    struct Frame {
        const char* path;
        bool captureEngine;
    } frames[] = {
        {"C:\\Program Files\\Capture Engine\\capture_hook_x64.dll", true},
        {"C:\\WINDOWS\\SYSTEM32\\dxgi.dll", false},
        {ubisoftOverlay, false},
        {slDlssG, false},
        {gameExe, false},
    };

    FrameKind kinds[5] = {};
    for (int i = 0; i < 5; ++i) {
        kinds[i] = ClassifyFrame(frames[i].path, frames[i].captureEngine, kSystemDirectory);
    }

    EXPECT_EQ(kinds[0], FrameKind::kCaptureEngine);
    EXPECT_EQ(kinds[1], FrameKind::kGraphicsDispatch);
    EXPECT_EQ(kinds[2], FrameKind::kThirdPartyOverlay);
    EXPECT_EQ(kinds[3], FrameKind::kOther);
    EXPECT_EQ(kinds[4], FrameKind::kOther);

    const int originator = SelectOriginatorFrame(kinds, 5);
    ASSERT_EQ(originator, 3);
    EXPECT_EQ(ClassifyOriginatorModule(frames[originator].path, false), Originator::kStreamline);
}

TEST_F(PresentOriginatorPolicyTest, BothSteamAndUbisoftOverlaysAreSkippedAsThirdPartyOverlays) {
    const char* ubisoftOverlay = "C:\\Program Files (x86)\\Ubisoft\\Ubisoft Game Launcher\\overlay64.dll";
    const char* steamOverlay = "C:\\Program Files (x86)\\Steam\\gameoverlayrenderer64.dll";
    const char* slInterposer = "C:\\npi\\sl\\sl.interposer.dll";
    const char* gameExe = "D:\\AFOP\\afop.exe";

    struct Frame {
        const char* path;
        bool captureEngine;
    } frames[] = {
        {"C:\\Program Files\\Capture Engine\\capture_hook_x64.dll", true},
        {"C:\\WINDOWS\\SYSTEM32\\dxgi.dll", false},
        {ubisoftOverlay, false},
        {steamOverlay, false},
        {slInterposer, false},
        {gameExe, false},
    };

    FrameKind kinds[6] = {};
    for (int i = 0; i < 6; ++i) {
        kinds[i] = ClassifyFrame(frames[i].path, frames[i].captureEngine, kSystemDirectory);
    }

    EXPECT_EQ(kinds[2], FrameKind::kThirdPartyOverlay);
    EXPECT_EQ(kinds[3], FrameKind::kThirdPartyOverlay);

    const int originator = SelectOriginatorFrame(kinds, 6);
    ASSERT_EQ(originator, 4);
    EXPECT_EQ(ClassifyOriginatorModule(frames[originator].path, false), Originator::kStreamline);
}

TEST_F(PresentOriginatorPolicyTest, TheUbisoftOverlayCallStackResolvesApplicationOriginatorWithoutFG) {
    const char* ubisoftOverlay = "C:\\Program Files (x86)\\Ubisoft\\Ubisoft Game Launcher\\overlay64.dll";
    const char* gameExe = "D:\\AFOP\\afop.exe";

    struct Frame {
        const char* path;
        bool captureEngine;
    } frames[] = {
        {"C:\\Program Files\\Capture Engine\\capture_hook_x64.dll", true},
        {"C:\\WINDOWS\\SYSTEM32\\dxgi.dll", false},
        {ubisoftOverlay, false},
        {gameExe, false},
    };

    FrameKind kinds[4] = {};
    for (int i = 0; i < 4; ++i) {
        kinds[i] = ClassifyFrame(frames[i].path, frames[i].captureEngine, kSystemDirectory);
    }

    EXPECT_EQ(kinds[2], FrameKind::kThirdPartyOverlay);

    const int originator = SelectOriginatorFrame(kinds, 4);
    ASSERT_EQ(originator, 3);
    EXPECT_EQ(ClassifyOriginatorModule(frames[originator].path, false), Originator::kApplication);
}

TEST_F(PresentOriginatorPolicyTest, DirectoryWithOverlay64NameRemainsApplicationOriginator) {
    const char* gameExe = "D:\\Games\\overlay64-test\\game.exe";
    struct Frame {
        const char* path;
        bool captureEngine;
    } frames[] = {
        {"C:\\Program Files\\Capture Engine\\capture_hook_x64.dll", true},
        {"C:\\WINDOWS\\SYSTEM32\\dxgi.dll", false},
        {gameExe, false},
    };

    FrameKind kinds[3] = {};
    for (int i = 0; i < 3; ++i) {
        kinds[i] = ClassifyFrame(frames[i].path, frames[i].captureEngine, kSystemDirectory);
    }

    EXPECT_EQ(kinds[2], FrameKind::kOther);
    const int originator = SelectOriginatorFrame(kinds, 3);
    ASSERT_EQ(originator, 2);
    EXPECT_EQ(ClassifyOriginatorModule(frames[originator].path, false), Originator::kApplication);
}

TEST_F(PresentOriginatorPolicyTest, UnrelatedOverlay64RemainsApplicationOriginator) {
    const char* gameOverlay = "D:\\Games\\Example\\overlay64.dll";
    struct Frame {
        const char* path;
        bool captureEngine;
    } frames[] = {
        {"C:\\Program Files\\Capture Engine\\capture_hook_x64.dll", true},
        {"C:\\WINDOWS\\SYSTEM32\\dxgi.dll", false},
        {gameOverlay, false},
    };

    FrameKind kinds[3] = {};
    for (int i = 0; i < 3; ++i) {
        kinds[i] = ClassifyFrame(frames[i].path, frames[i].captureEngine, kSystemDirectory);
    }

    EXPECT_EQ(kinds[2], FrameKind::kOther);
    const int originator = SelectOriginatorFrame(kinds, 3);
    ASSERT_EQ(originator, 2);
    EXPECT_EQ(ClassifyOriginatorModule(frames[originator].path, false), Originator::kApplication);
}

}  // namespace

namespace {

// A D3D12 command-list creation's frames (innermost first), classified the way present_origin.cpp classifies them.
constexpr const char* kCaptureEngineFrame = R"(C:\Program Files\Capture Engine\capture_hook_x64.dll)";
struct CreationFrames {
    CreationFrames(std::initializer_list<const char*> paths) {
        for (const char* path : paths) {
            kinds[count] = ClassifyFrame(path, path == kCaptureEngineFrame, kSystemDirectory);
            translationLayer[count] = IsTranslationLayerModulePath(path, kSystemDirectory);
            ++count;
        }
    }
    int Requester() const { return SelectTranslatedRequesterFrame(kinds, translationLayer, count); }
    FrameKind kinds[10] = {};
    bool translationLayer[10] = {};
    int count = 0;
};

}  // namespace

// Only the system's translation layers record another API's work as D3D12 lists; DXGI and the D3D12 runtime create
// lists for their own work, and a same-named proxy is code of its own.
TEST_F(PresentOriginatorPolicyTest, OnlyTheSystemsTranslationLayersRecordAnotherApisWork) {
    EXPECT_TRUE(IsTranslationLayerModulePath(R"(C:\WINDOWS\SYSTEM32\d3d11on12.dll)", kSystemDirectory));
    EXPECT_TRUE(IsTranslationLayerModulePath(R"(c:\windows\system32\D3D9On12.dll)", kSystemDirectory));
    EXPECT_FALSE(IsTranslationLayerModulePath(R"(C:\WINDOWS\SYSTEM32\dxgi.dll)", kSystemDirectory));
    EXPECT_FALSE(IsTranslationLayerModulePath(R"(C:\WINDOWS\SYSTEM32\D3D12Core.dll)", kSystemDirectory));
    EXPECT_FALSE(IsTranslationLayerModulePath(R"(C:\WINDOWS\SYSTEM32\d3d12.dll)", kSystemDirectory));
    EXPECT_FALSE(IsTranslationLayerModulePath(R"(C:\WINDOWS\SYSTEM32\d3d11.dll)", kSystemDirectory));
    EXPECT_FALSE(IsTranslationLayerModulePath(R"(D:\Games\Game\d3d11on12.dll)", kSystemDirectory));
    EXPECT_FALSE(IsTranslationLayerModulePath("", kSystemDirectory));
    EXPECT_FALSE(IsTranslationLayerModulePath(nullptr, kSystemDirectory));
    EXPECT_TRUE(IsGraphicsDispatchModulePath(R"(C:\WINDOWS\SYSTEM32\d3d9on12.dll)", kSystemDirectory));
}

// RTSS draws its D3D12 OSD through D3D11On12 (Strange Brigade DX12, 20261201_214437): d3d11on12.dll creates and submits
// the command lists under the D3D11 runtime, so only the first module above those system frames names the overlay.
TEST_F(PresentOriginatorPolicyTest, ATranslationLayerCreationServesTheFirstModuleAboveTheSystemFrames) {
    const CreationFrames frames{
        kCaptureEngineFrame,
        R"(C:\WINDOWS\SYSTEM32\d3d11on12.dll)",
        R"(C:\WINDOWS\SYSTEM32\d3d11on12.dll)",
        R"(C:\WINDOWS\SYSTEM32\d3d11.dll)",
        "",
        R"(C:\Program Files (x86)\RivaTuner Statistics Server\RTSSHooks64.dll)",
        R"(C:\Program Files (x86)\Steam\gameoverlayrenderer64.dll)",
        R"(D:\SteamLibrary\steamapps\common\StrangeBrigade\StrangeBrigade_DX12.exe)",
    };
    EXPECT_EQ(frames.kinds[1], FrameKind::kGraphicsDispatch);
    EXPECT_EQ(frames.kinds[3], FrameKind::kGraphicsDispatch);
    ASSERT_EQ(frames.kinds[5], FrameKind::kThirdPartyOverlay);
    EXPECT_EQ(frames.Requester(), 5);
    int owner = -2;
    EXPECT_EQ(ClassifyDispatchedCreation(frames.kinds, frames.translationLayer, frames.count, &owner),
              DispatchedCreationOwner::kOverlay);
    EXPECT_EQ(owner, 5);
}

// DXGI creates a swap chain's present command list inside the hooks that forward the game's CreateSwapChain - Steam's
// and RTSS's - and submits it inside every Present. Taken for Steam's (Strange Brigade DX12, 20261202_084223), DXGI's
// submission after CE's Present claimed the next frame's capture on every frame and the recording froze.
TEST_F(PresentOriginatorPolicyTest, ASwapChainsOwnListsCreatedInsideAnOverlaysHookAreNobodysRequest) {
    const CreationFrames steam{
        kCaptureEngineFrame,
        R"(C:\WINDOWS\SYSTEM32\D3D12Core.dll)",
        R"(C:\WINDOWS\SYSTEM32\dxgi.dll)",
        R"(C:\WINDOWS\SYSTEM32\dxgi.dll)",
        kCaptureEngineFrame,
        "",
        R"(C:\Program Files (x86)\Steam\gameoverlayrenderer64.dll)",
        R"(D:\SteamLibrary\steamapps\common\StrangeBrigade\StrangeBrigade_DX12.exe)",
    };
    ASSERT_EQ(steam.kinds[6], FrameKind::kThirdPartyOverlay);
    EXPECT_EQ(steam.Requester(), -1);
    int owner = -2;
    EXPECT_EQ(ClassifyDispatchedCreation(steam.kinds, steam.translationLayer, steam.count, &owner),
              DispatchedCreationOwner::kSystemInsideOverlay);
    EXPECT_EQ(owner, 6) << "the log names the overlay whose hook the system created the list in";
    const CreationFrames rtss{
        R"(C:\WINDOWS\SYSTEM32\d3d12.dll)",
        R"(C:\WINDOWS\SYSTEM32\dxgi.dll)",
        R"(C:\Program Files (x86)\RivaTuner Statistics Server\RTSSHooks64.dll)",
    };
    EXPECT_EQ(rtss.Requester(), -1);
    // A translation layer further down the same stack still makes the overlay's own D3D11On12 work its request.
    const CreationFrames resized{
        R"(C:\WINDOWS\SYSTEM32\d3d11on12.dll)",
        R"(C:\WINDOWS\SYSTEM32\dxgi.dll)",
        R"(C:\Program Files (x86)\RivaTuner Statistics Server\RTSSHooks64.dll)",
    };
    EXPECT_EQ(resized.Requester(), 2);
}

// The game's own D3D11On12 use (UI, video) is the game's: its first module above the system frames is the game even
// when an overlay's hook is further up the stack.
TEST_F(PresentOriginatorPolicyTest, AGamesOwnTranslationLayerWorkIsNeverAnOverlays) {
    const CreationFrames frames{
        kCaptureEngineFrame,
        R"(C:\WINDOWS\SYSTEM32\d3d11on12.dll)",
        R"(D:\Games\Game\Game.exe)",
        R"(C:\Program Files (x86)\RivaTuner Statistics Server\RTSSHooks64.dll)",
    };
    EXPECT_EQ(frames.Requester(), 2);
    EXPECT_EQ(frames.kinds[2], FrameKind::kOther);
    EXPECT_EQ(ClassifyDispatchedCreation(frames.kinds, frames.translationLayer, frames.count, nullptr),
              DispatchedCreationOwner::kOther);
    // DXGI's own list for the game's CreateSwapChain: the system's, and no overlay's either.
    const CreationFrames swapchain{
        R"(C:\WINDOWS\SYSTEM32\dxgi.dll)",
        R"(D:\Games\Game\Game.exe)",
    };
    EXPECT_EQ(ClassifyDispatchedCreation(swapchain.kinds, swapchain.translationLayer, swapchain.count, nullptr),
              DispatchedCreationOwner::kOther);
}

// No translation layer between the creation and its caller: nothing to attribute (the immediate caller decides).
TEST_F(PresentOriginatorPolicyTest, ACreationWithoutATranslationLayerHasNoRequester) {
    const FrameKind direct[] = {FrameKind::kCaptureEngine, FrameKind::kOther, FrameKind::kThirdPartyOverlay};
    const bool none[3] = {};
    EXPECT_EQ(SelectTranslatedRequesterFrame(direct, none, 3), -1);
    int owner = -2;
    EXPECT_EQ(ClassifyDispatchedCreation(direct, none, 3, &owner), DispatchedCreationOwner::kNone);
    EXPECT_EQ(owner, -1);
    EXPECT_EQ(ClassifyDispatchedCreation(nullptr, none, 3, &owner), DispatchedCreationOwner::kNone);
    const FrameKind overlayFirst[] = {FrameKind::kNoImage, FrameKind::kThirdPartyOverlay, FrameKind::kGraphicsDispatch};
    const bool translationAfter[3] = {false, false, true};
    EXPECT_EQ(SelectTranslatedRequesterFrame(overlayFirst, translationAfter, 3), -1);
    const FrameKind onlySystem[] = {FrameKind::kGraphicsDispatch, FrameKind::kGraphicsDispatch};
    const bool both[2] = {true, true};
    EXPECT_EQ(SelectTranslatedRequesterFrame(onlySystem, both, 2), -1);
    EXPECT_EQ(SelectTranslatedRequesterFrame(nullptr, both, 2), -1);
    EXPECT_EQ(SelectTranslatedRequesterFrame(onlySystem, nullptr, 2), -1);
    // A same-named proxy outside the system directory is code of its own, not a translation layer to look through.
    const CreationFrames proxy{
        R"(D:\Games\Game\d3d11on12.dll)",
        R"(C:\Program Files (x86)\RivaTuner Statistics Server\RTSSHooks64.dll)",
    };
    EXPECT_EQ(proxy.Requester(), -1);
}
