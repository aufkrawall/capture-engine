#include <gtest/gtest.h>

#include <filesystem>
#include <string>

#include "hook/present/vulkan_renderer_policy.h"
#include "source_fragment_reader.h"

namespace {

using ce::vulkan_renderer_policy::ShouldInstallD3D11Hooks;
using ce::vulkan_renderer_policy::ShouldRunD3D11TempSwapchainProbe;

TEST(D3D11HookInstallPolicyTest, NativeLegacyRendererSuppressesSpeculativeDX11Hooks) {
    // In a native legacy game (e.g. D3D9 Borderlands 2 or DirectDraw title),
    // CE loads d3d11.dll on frame 1 for internal shared-texture capture interop.
    // DX11Hook::Init() must NOT be triggered unless an actual D3D11/10 device was created.
    EXPECT_FALSE(ShouldInstallD3D11Hooks(
        /*vulkanActive=*/false,
        /*hookAlreadyInstalled=*/false,
        /*d3d11Or10DllPresent=*/true,
        /*d3d11Or10DeviceCreated=*/false,
        /*d3d12DeviceCreated=*/false,
        /*confirmedNativeLegacyRendererActive=*/true));
}

TEST(D3D11HookInstallPolicyTest, LegacyRendererWithConfirmedD3D11DeviceInstallsHooks) {
    // If a game initially used D3D9 for an intro and then created a D3D11 device,
    // D3D11 hooks must be installed.
    EXPECT_TRUE(ShouldInstallD3D11Hooks(
        /*vulkanActive=*/false,
        /*hookAlreadyInstalled=*/false,
        /*d3d11Or10DllPresent=*/true,
        /*d3d11Or10DeviceCreated=*/true,
        /*d3d12DeviceCreated=*/false,
        /*confirmedNativeLegacyRendererActive=*/true));
}

TEST(D3D11HookInstallPolicyTest, StandardD3D11GameInstallsHooks) {
    EXPECT_TRUE(ShouldInstallD3D11Hooks(
        /*vulkanActive=*/false,
        /*hookAlreadyInstalled=*/false,
        /*d3d11Or10DllPresent=*/true,
        /*d3d11Or10DeviceCreated=*/false,
        /*d3d12DeviceCreated=*/false,
        /*confirmedNativeLegacyRendererActive=*/false));
}

TEST(D3D11HookInstallPolicyTest, VulkanOrAlreadyInstalledSkipsInstall) {
    EXPECT_FALSE(ShouldInstallD3D11Hooks(
        /*vulkanActive=*/true,
        /*hookAlreadyInstalled=*/false,
        /*d3d11Or10DllPresent=*/true,
        /*d3d11Or10DeviceCreated=*/true,
        /*d3d12DeviceCreated=*/false,
        /*confirmedNativeLegacyRendererActive=*/false));

    EXPECT_FALSE(ShouldInstallD3D11Hooks(
        /*vulkanActive=*/false,
        /*hookAlreadyInstalled=*/true,
        /*d3d11Or10DllPresent=*/true,
        /*d3d11Or10DeviceCreated=*/true,
        /*d3d12DeviceCreated=*/false,
        /*confirmedNativeLegacyRendererActive=*/false));
}

TEST(D3D11HookInstallPolicyTest, D3D12WithoutD3D11DeviceSkipsInstall) {
    EXPECT_FALSE(ShouldInstallD3D11Hooks(
        /*vulkanActive=*/false,
        /*hookAlreadyInstalled=*/false,
        /*d3d11Or10DllPresent=*/true,
        /*d3d11Or10DeviceCreated=*/false,
        /*d3d12DeviceCreated=*/true,
        /*confirmedNativeLegacyRendererActive=*/false));
}

TEST(D3D11HookInstallPolicySourceTest, MainInstallEvaluatesLegacyRendererActivity) {
    namespace fs = std::filesystem;
    const fs::path installPath = fs::current_path() / "hook" / "runtime" / "main_install.cpp";
    ASSERT_TRUE(fs::exists(installPath));

    const std::string source = ce::test_source::ReadFile(installPath);
    ASSERT_FALSE(source.empty());

    EXPECT_NE(source.find("confirmedNativeLegacyRendererActive ="), std::string::npos);
    EXPECT_NE(source.find("WasGameD3D9DeviceCreated()"), std::string::npos);
    EXPECT_NE(source.find("WasDirectDrawInterfaceObserved()"), std::string::npos);
    EXPECT_NE(source.find("ce::vulkan_renderer_policy::ShouldInstallD3D11Hooks("), std::string::npos);
}

TEST(D3D11HookInstallPolicyTest, TempSwapchainProbeSkipsWhenFrameGenerationRuntimeIsLoaded) {
    EXPECT_FALSE(ShouldRunD3D11TempSwapchainProbe(
        /*frameGenerationRuntimeLoaded=*/true,
        /*nonSystemDxgiProxyLoaded=*/false,
        /*d3d12DllPresent=*/true,
        /*d3d11Or10DeviceCreated=*/false));
    EXPECT_FALSE(ShouldRunD3D11TempSwapchainProbe(
        /*frameGenerationRuntimeLoaded=*/true,
        /*nonSystemDxgiProxyLoaded=*/true,
        /*d3d12DllPresent=*/true,
        /*d3d11Or10DeviceCreated=*/true));
}

TEST(D3D11HookInstallPolicyTest, TempSwapchainProbeSkipsForDxgiProxyInD3D12ProcessWithoutD3D11Device) {
    // OptiScaler / game-folder dxgi.dll proxy in a D3D12 game before sl.interposer loads and
    // before any application D3D11/10 device exists must not receive a synthetic D3D11 WARP swapchain.
    EXPECT_FALSE(ShouldRunD3D11TempSwapchainProbe(
        /*frameGenerationRuntimeLoaded=*/false,
        /*nonSystemDxgiProxyLoaded=*/true,
        /*d3d12DllPresent=*/true,
        /*d3d11Or10DeviceCreated=*/false));
}

TEST(D3D11HookInstallPolicyTest, TempSwapchainProbeRunsForPureD3D11AndLateInjectedProxyD3D11Games) {
    // Pure D3D11 game (even if d3d12.dll is loaded transitively).
    EXPECT_TRUE(ShouldRunD3D11TempSwapchainProbe(
        /*frameGenerationRuntimeLoaded=*/false,
        /*nonSystemDxgiProxyLoaded=*/false,
        /*d3d12DllPresent=*/true,
        /*d3d11Or10DeviceCreated=*/false));
    // Late-injected pure D3D11 game with ReShade as dxgi.dll (no d3d12.dll, no FG runtime).
    EXPECT_TRUE(ShouldRunD3D11TempSwapchainProbe(
        /*frameGenerationRuntimeLoaded=*/false,
        /*nonSystemDxgiProxyLoaded=*/true,
        /*d3d12DllPresent=*/false,
        /*d3d11Or10DeviceCreated=*/false));
    // App actually created a D3D11 device without an FG runtime loaded.
    EXPECT_TRUE(ShouldRunD3D11TempSwapchainProbe(
        /*frameGenerationRuntimeLoaded=*/false,
        /*nonSystemDxgiProxyLoaded=*/true,
        /*d3d12DllPresent=*/true,
        /*d3d11Or10DeviceCreated=*/true));
}

TEST(D3D11HookInstallPolicySourceTest, DX11HookGuardsTempSwapchainProbeBeforeScanning) {
    namespace fs = std::filesystem;
    const fs::path dx11Path = fs::current_path() / "hook" / "d3d11" / "dx11_hook.cpp";
    ASSERT_TRUE(fs::exists(dx11Path));

    const std::string source = ce::test_source::ReadLogicalSource(dx11Path);
    ASSERT_FALSE(source.empty());

    const size_t guardPos = source.find("ce::vulkan_renderer_policy::ShouldRunD3D11TempSwapchainProbe(");
    const size_t scanPos = source.find("DX11: Scanning for pre-existing swapchains...");
    ASSERT_NE(guardPos, std::string::npos);
    ASSERT_NE(scanPos, std::string::npos);
    EXPECT_LT(guardPos, scanPos);
}

}  // namespace
