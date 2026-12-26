#include <gtest/gtest.h>

#include <filesystem>
#include <cstdint>

#include "hook/present/dxgi_shared.h"
#include "hook/present/vulkan_renderer_policy.h"
#include "source_fragment_reader.h"

namespace {

using ce::vulkan_renderer_policy::HasD3DUsageEvidence;
using ce::vulkan_renderer_policy::IsPublishedInheritedRenderer;
using ce::vulkan_renderer_policy::ShouldBootstrapD3D9Hooks;
using ce::vulkan_renderer_policy::ShouldApplyProcessLocalRuntimeOverrides;
using ce::vulkan_renderer_policy::ShouldInstallEarlyD3DDXGIHooks;
using ce::vulkan_renderer_policy::ShouldEnableVulkanLayerForProfile;
using ce::vulkan_renderer_policy::ShouldPublishHookAsSource;
using ce::vulkan_renderer_policy::ShouldSuppressSpeculativeDX12Bootstrap;
using ce::vulkan_renderer_policy::ShouldTreatVulkanAsActiveRenderer;

// RAII restore for the process-global present-path flag.
class ScopedVulkanPresentFlag {
public:
    ScopedVulkanPresentFlag() : previous_(DXGIShared::IsVulkanActive()) {}
    ~ScopedVulkanPresentFlag() { DXGIShared::SetVulkanActiveForDXGIPresentPath(previous_); }

private:
    bool previous_;
};

} // namespace

TEST(VulkanRendererPolicyTest, Dx12Ue5WithVulkanLoaderIsNotVulkanActive) {
    // RoboCop: Rogue City (UE5, DX12) loads vulkan-1.dll as a transitive
    // dependency. d3d12.dll presence is D3D usage evidence, so the DXGI
    // present/overlay path must stay enabled (regression for the session
    // where the overlay never rendered because the present path latched
    // "Vulkan active" from module presence alone).
    const bool d3dEvidence = HasD3DUsageEvidence(
        /*dxvkD3D11WrapperLoaded=*/false,
        /*d3d12DeviceCreated=*/false,
        /*d3d11Or10DeviceCreated=*/false,
        /*legacyD3DLoaded=*/false,
        /*d3d12DllPresent=*/true,
        /*d3d11DllPresent=*/false);
    EXPECT_TRUE(d3dEvidence);
    EXPECT_FALSE(ShouldTreatVulkanAsActiveRenderer(/*vulkanModuleLoaded=*/true,
                                                   /*vulkanLayerOwned=*/false, d3dEvidence));
}

TEST(VulkanRendererPolicyTest, D3d11RuntimePresenceIsD3DEvidenceForDx11Titles) {
    const bool d3dEvidence = HasD3DUsageEvidence(
        false, false, false, false, false, /*d3d11DllPresent=*/true);
    EXPECT_TRUE(d3dEvidence);
    EXPECT_FALSE(ShouldTreatVulkanAsActiveRenderer(true, false, d3dEvidence));
}

TEST(VulkanRendererPolicyTest, PureVulkanWithoutD3DEvidenceIsVulkanActive) {
    const bool noD3dEvidence = HasD3DUsageEvidence(false, false, false, false, false, false);
    EXPECT_FALSE(noD3dEvidence);
    EXPECT_TRUE(ShouldTreatVulkanAsActiveRenderer(true, false, noD3dEvidence));
}

TEST(VulkanRendererPolicyTest, VulkanLayerOwnershipWinsOverD3DEvidence) {
    // A Vulkan-layer-owned session keeps DXGI pass-through even if a D3D
    // module is loaded in the same process.
    const bool d3dEvidence = HasD3DUsageEvidence(false, true, false, false, true, false);
    EXPECT_TRUE(d3dEvidence);
    EXPECT_TRUE(ShouldTreatVulkanAsActiveRenderer(false, true, d3dEvidence));
}

TEST(VulkanRendererPolicyTest, DxvkD3d11IsVulkanBackedWithoutRealD3D12Device) {
    // DXVK's d3d11.dll is a Vulkan front-end: d3d11.dll presence alone is not
    // D3D evidence, so the Vulkan layer keeps ownership.
    const bool d3dEvidence = HasD3DUsageEvidence(
        /*dxvkD3D11WrapperLoaded=*/true,
        /*d3d12DeviceCreated=*/false,
        /*d3d11Or10DeviceCreated=*/false,
        /*legacyD3DLoaded=*/false,
        /*d3d12DllPresent=*/false,
        /*d3d11DllPresent=*/true);
    EXPECT_FALSE(d3dEvidence);
    EXPECT_TRUE(ShouldTreatVulkanAsActiveRenderer(true, false, d3dEvidence));
}

TEST(VulkanRendererPolicyTest, DxvkWithRealD3D12DeviceIsD3DEvidence) {
    const bool d3dEvidence = HasD3DUsageEvidence(
        /*dxvkD3D11WrapperLoaded=*/true,
        /*d3d12DeviceCreated=*/true,
        /*d3d11Or10DeviceCreated=*/false,
        /*legacyD3DLoaded=*/false,
        /*d3d12DllPresent=*/false,
        /*d3d11DllPresent=*/true);
    EXPECT_TRUE(d3dEvidence);
    EXPECT_FALSE(ShouldTreatVulkanAsActiveRenderer(true, false, d3dEvidence));
}

TEST(VulkanRendererPolicyTest, DeviceCreationAndLegacyModulesAreD3DEvidence) {
    EXPECT_TRUE(HasD3DUsageEvidence(false, /*d3d12DeviceCreated=*/true, false, false, false, false));
    EXPECT_TRUE(HasD3DUsageEvidence(false, false, /*d3d11Or10DeviceCreated=*/true, false, false, false));
    EXPECT_TRUE(HasD3DUsageEvidence(false, false, false, /*legacyD3DLoaded=*/true, false, false));
}

TEST(VulkanRendererPolicyTest, NoVulkanModuleMeansNotVulkanActive) {
    const bool noD3dEvidence = HasD3DUsageEvidence(false, false, false, false, false, false);
    EXPECT_FALSE(ShouldTreatVulkanAsActiveRenderer(false, false, noD3dEvidence));
}

TEST(VulkanRendererPolicyTest, ResidentCaptureLayerSuppressesSpeculativeEarlyD3DHooks) {
    EXPECT_FALSE(ShouldInstallEarlyD3DDXGIHooks(/*vulkanLayerModuleLoaded=*/true));
    EXPECT_TRUE(ShouldInstallEarlyD3DDXGIHooks(/*vulkanLayerModuleLoaded=*/false));
}

TEST(VulkanRendererPolicySourceTest, FinalDxgiFifoPathIsPresentOnlyAndNonPacing) {
    namespace fs = std::filesystem;
    const std::string hookThread =
        ce::test_source::ReadFile(fs::current_path() / "hook" / "runtime" / "main_hookthread.cpp");
    const std::string factories =
        ce::test_source::ReadFile(fs::current_path() / "hook" / "wrappers" / "wrapper_hooks.cpp");
    const std::string install =
        ce::test_source::ReadFile(fs::current_path() / "hook" / "runtime" / "main_install.cpp");
    const std::string finalPresent = ce::test_source::ReadFile(
        fs::current_path() / "hook" / "wrappers" / "vulkan_dxgi_fifo_present.cpp");
    ASSERT_FALSE(hookThread.empty());
    ASSERT_FALSE(factories.empty());
    ASSERT_FALSE(install.empty());
    ASSERT_FALSE(finalPresent.empty());

    const size_t configLoaded = hookThread.find("GetActiveGraphicsConfig();");
    const size_t registerFactory =
        hookThread.find("RegisterDynamicFactoryHooks(vulkanLayerModuleLoaded)");
    const size_t armRouter = hookThread.find("InitializeGetProcAddressHook();");
    ASSERT_NE(configLoaded, std::string::npos);
    ASSERT_NE(registerFactory, std::string::npos);
    ASSERT_NE(armRouter, std::string::npos);
    EXPECT_LT(configLoaded, registerFactory);
    EXPECT_LT(registerFactory, armRouter);

    EXPECT_NE(factories.find("MaybeInstallFactoryHooks"), std::string::npos);
    EXPECT_NE(install.find("RegisterDynamicFactoryHooks(vulkanLayerModuleLoaded)"),
              std::string::npos);
    EXPECT_NE(finalPresent.find("QueryInterface(IID_PPV_ARGS(&factory0))"), std::string::npos);
    EXPECT_NE(finalPresent.find("QueryInterface(IID_PPV_ARGS(&factory2))"), std::string::npos);
    EXPECT_NE(finalPresent.find("vtable[10]"), std::string::npos);
    EXPECT_NE(finalPresent.find("vtable[15]"), std::string::npos);
    EXPECT_NE(finalPresent.find("vtable[16]"), std::string::npos);
    EXPECT_NE(finalPresent.find("vtable[24]"), std::string::npos);
    EXPECT_NE(finalPresent.find("InlineHook::InstallPublished"), std::string::npos);
    EXPECT_NE(finalPresent.find("COM vtable untouched"), std::string::npos);
    EXPECT_EQ(finalPresent.find("VTableHook::Create"), std::string::npos);
    EXPECT_EQ(finalPresent.find("VirtualProtect"), std::string::npos);
    EXPECT_EQ(finalPresent.find("DetourFactoryQueryInterface"), std::string::npos);
    EXPECT_EQ(finalPresent.find("DetourSwapchainQueryInterface"), std::string::npos);

    // Single hook owner (F1): the wrapper carries only the four factory creation
    // bodies. Every Present/Present1 interception - entry, prepend, and deep body
    // - belongs to DXGIShared, and the wrapper forwards its per-present decision
    // through ApplyFinalPresentPolicy instead of hooking anything itself.
    EXPECT_EQ(finalPresent.find("DetourPresent"), std::string::npos);
    EXPECT_EQ(finalPresent.find("InstallPresentBodyHook"), std::string::npos);
    EXPECT_EQ(finalPresent.find("InstallDeepHookPublished"), std::string::npos);
    EXPECT_EQ(finalPresent.find("vtable[8]"), std::string::npos);
    EXPECT_EQ(finalPresent.find("vtable[22]"), std::string::npos);
    EXPECT_EQ(finalPresent.find("vtable1"), std::string::npos);
    EXPECT_EQ(finalPresent.find("PresentFn"), std::string::npos);
    EXPECT_EQ(finalPresent.find("g_present"), std::string::npos);
    EXPECT_EQ(finalPresent.find("QueryInterface(IID_PPV_ARGS(&swapchain1))"), std::string::npos)
        << "the WSI route must not take COM ownership of any swapchain";
    EXPECT_EQ(finalPresent.find("original(swapchain"), std::string::npos)
        << "the wrapper has no present detour left to forward through";
    EXPECT_NE(finalPresent.find(
                  "void ApplyFinalPresentPolicy(IDXGISwapChain* swapchain, UINT& syncInterval, UINT& flags,"),
              std::string::npos);
    EXPECT_NE(finalPresent.find("ShouldRewriteFinalPresent("), std::string::npos);
    EXPECT_NE(finalPresent.find("forceFifo, registered, "
                                "ce::vulkan_layer_bridge::DeviceEnabledPresentMetering)"),
              std::string::npos)
        << "the rewrite stays scoped to the metered device whose present mode CE stood down from";
    EXPECT_NE(finalPresent.find("g_observedSwapchains.Register(swapchain)"), std::string::npos);
    EXPECT_NE(finalPresent.find("vulkan_dxgi_fifo_registry::ObservedSwapchainRegistry"),
              std::string::npos);
    EXPECT_NE(finalPresent.find("DXGIShared::InstallPresentInlineHooks(swapchain)"), std::string::npos)
        << "the physical Present hooks must come from DXGIShared's seam";
    // Passive install (F3): no armed/force precondition may sit between an
    // authorized creation and the physical hook install request.
    EXPECT_EQ(finalPresent.find("if (!ShouldForceFifoNow())"), std::string::npos);

    // Both authoritative DXGIShared present detours consult the one policy at
    // the top, after shutdown handling and before reentrancy/forwarding.
    const std::string sharedPresent =
        ce::test_source::ReadFile(fs::current_path() / "hook" / "present" / "dxgi_shared_present.cpp");
    const std::string sharedPresent1 =
        ce::test_source::ReadFile(fs::current_path() / "hook" / "present" / "dxgi_shared_present1.cpp");
    ASSERT_FALSE(sharedPresent.empty());
    ASSERT_FALSE(sharedPresent1.empty());
    const size_t presentPolicy = sharedPresent.find(
        "ce::vulkan_dxgi_fifo::ApplyFinalPresentPolicy(pSwapChain, SyncInterval, Flags,");
    const size_t present1Policy = sharedPresent1.find(
        "ce::vulkan_dxgi_fifo::ApplyFinalPresentPolicy(pSwapChain, SyncInterval, Flags,");
    ASSERT_NE(presentPolicy, std::string::npos);
    ASSERT_NE(present1Policy, std::string::npos);
    EXPECT_NE(sharedPresent.find("ce::vulkan_dxgi_fifo::FinalPresentVariant::kPresent)"),
              std::string::npos);
    EXPECT_NE(sharedPresent1.find("ce::vulkan_dxgi_fifo::FinalPresentVariant::kPresent1)"),
              std::string::npos);
    {
        const size_t shutdown = sharedPresent.find("HookIsShuttingDown()");
        // The thread-local recursion guard is the first reentrancy decision in
        // this detour.
        const size_t reentrancy = sharedPresent.find("s_presentRecurseDepth");
        ASSERT_NE(shutdown, std::string::npos);
        ASSERT_NE(reentrancy, std::string::npos);
        EXPECT_LT(shutdown, presentPolicy)
            << "the policy must run after shutdown handling";
        EXPECT_LT(presentPolicy, reentrancy)
            << "the parameter decision must precede every reentrancy/forwarding branch";
    }
    {
        const size_t shutdown = sharedPresent1.find("HookIsShuttingDown()");
        // The API-type probe opens the first forwarding branch of this detour.
        const size_t forwarding = sharedPresent1.find("DetectAPIType(pSwapChain)");
        ASSERT_NE(shutdown, std::string::npos);
        ASSERT_NE(forwarding, std::string::npos);
        EXPECT_LT(shutdown, present1Policy)
            << "the policy must run after shutdown handling";
        EXPECT_LT(present1Policy, forwarding)
            << "the parameter decision must precede every reentrancy/forwarding branch";
    }

    // The registry header adds no pacing or mutation surface of its own.
    const std::string registryHeader = ce::test_source::ReadFile(
        fs::current_path() / "hook" / "present" / "vulkan_dxgi_fifo_registry.h");
    ASSERT_FALSE(registryHeader.empty());
    EXPECT_EQ(registryHeader.find("mutex"), std::string::npos);
    EXPECT_EQ(registryHeader.find("VirtualProtect"), std::string::npos);
    EXPECT_EQ(registryHeader.find("VTableHook"), std::string::npos);
    EXPECT_EQ(registryHeader.find("WaitForSingleObject"), std::string::npos);
    EXPECT_EQ(registryHeader.find("Sleep("), std::string::npos);
    EXPECT_EQ(registryHeader.find("SetMaximumFrameLatency"), std::string::npos);

    EXPECT_EQ(finalPresent.find("WaitForSingleObject"), std::string::npos);
    EXPECT_EQ(finalPresent.find("SetMaximumFrameLatency"), std::string::npos);
    EXPECT_EQ(finalPresent.find("FRAME_LATENCY_WAITABLE_OBJECT"), std::string::npos);
    EXPECT_EQ(finalPresent.find("FpsLimiter"), std::string::npos);
    EXPECT_EQ(finalPresent.find("Sleep("), std::string::npos);
    EXPECT_EQ(finalPresent.find("Portal"), std::string::npos);
}

// True WSI scoping (F2) end to end: the swapchain registry is filled only from
// swapchains whose target window backs a live Vulkan Win32 surface, the layer
// publishes/retires those HWNDs around its surface hooks, and the hook side
// consumes them through the resident layer's exported query - fail-closed,
// with no IPC, file mapping, or module-name heuristics.
TEST(VulkanRendererPolicySourceTest, SwapchainRegistrationIsScopedToLiveVulkanSurfaces) {
    namespace fs = std::filesystem;
    const fs::path root = fs::current_path();
    const std::string finalPresent = ce::test_source::ReadFile(
        root / "hook" / "wrappers" / "vulkan_dxgi_fifo_present.cpp");
    const std::string layerState =
        ce::test_source::ReadFile(root / "hook" / "vulkan_layer" / "vulkan_layer_state.cpp");
    const std::string layerSwapchain =
        ce::test_source::ReadFile(root / "hook" / "vulkan_layer" / "vulkan_layer_swapchain.cpp");
    const std::string layerMain =
        ce::test_source::ReadFile(root / "hook" / "vulkan_layer" / "layer_main.cpp");
    const std::string layerBridgeHeader =
        ce::test_source::ReadFile(root / "hook" / "vulkan_layer" / "layer_wsi_surface_bridge.h");
    const std::string layerBridge =
        ce::test_source::ReadFile(root / "hook" / "vulkan_layer" / "layer_wsi_surface_bridge.cpp");
    const std::string tableHeader =
        ce::test_source::ReadFile(root / "hook" / "present" / "vulkan_wsi_surface_table.h");
    ASSERT_FALSE(finalPresent.empty());
    ASSERT_FALSE(layerState.empty());
    ASSERT_FALSE(layerSwapchain.empty());
    ASSERT_FALSE(layerMain.empty());
    ASSERT_FALSE(layerBridgeHeader.empty());
    ASSERT_FALSE(layerBridge.empty());
    ASSERT_FALSE(tableHeader.empty());

    // Authorize on the real Win32 target of each creation route; CoreWindow and
    // Composition cannot be Win32 WSI targets and pass through unregistered.
    EXPECT_NE(finalPresent.find("RegisterAuthorizedSwapchain(*swapchain, \"CreateSwapChainForHwnd\", window)"),
              std::string::npos);
    EXPECT_NE(finalPresent.find(
                  "RegisterAuthorizedSwapchain(*swapchain, \"CreateSwapChain\", desc ? desc->OutputWindow : nullptr)"),
              std::string::npos);
    EXPECT_NE(finalPresent.find("RegisterAuthorizedSwapchain(*swapchain, \"CreateSwapChainForCoreWindow\", nullptr)"),
              std::string::npos);
    EXPECT_NE(finalPresent.find("RegisterAuthorizedSwapchain(*swapchain, \"CreateSwapChainForComposition\", nullptr)"),
              std::string::npos);
    EXPECT_NE(finalPresent.find("IsLiveVulkanSurfaceHwnd(window)"), std::string::npos);

    // The authorization source is the resident layer's exported query, not a
    // heuristic: no module names, no IPC, no file mapping on the query path.
    EXPECT_NE(finalPresent.find("CEVulkanLayerIsLiveVulkanSurfaceHwnd"), std::string::npos);
    EXPECT_NE(layerBridge.find("CEVulkanLayerIsLiveVulkanSurfaceHwnd"), std::string::npos);
    // The layer is linked with no .def file at all - __declspec(dllexport) is
    // the whole export mechanism. This assertion used to read layer.def, which
    // no link command has ever consumed, so it passed for months while the
    // export was absent and every authorization query failed closed in silence
    // (Portal RTX session 20260913_200614). The shipped DLL's export table is
    // checked by tools/verify_vulkan_layer_exports.py in the build itself.
    EXPECT_NE(layerBridgeHeader.find("extern \"C\" __declspec(dllexport) BOOL "
                                     "CEVulkanLayerIsLiveVulkanSurfaceHwnd(HWND window);"),
              std::string::npos);
    EXPECT_NE(layerBridge.find("LiveSurfaceHwndTable"), std::string::npos);

    // The hook caches the exported query in a function pointer, so the module
    // behind it must stay resident for the whole process lifetime. The layer
    // pins itself once it participates in an instance (it declines, and is
    // unloaded again, in non-target processes), and a failed pin declines the
    // layer; the hook's cache takes its own pin when it resolves the export.
    const size_t negotiate = layerMain.find("vkNegotiateLoaderLayerInterfaceVersion(VkNegotiateLayerInterface*");
    ASSERT_NE(negotiate, std::string::npos);
    const size_t participation = layerMain.find("if (!ShouldParticipateInThisProcess()) {", negotiate);
    const size_t pinFlag = layerMain.find("GET_MODULE_HANDLE_EX_FLAG_PIN", negotiate);
    const size_t fromAddressFlag = layerMain.find("GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS", pinFlag - 64);
    ASSERT_NE(participation, std::string::npos);
    ASSERT_NE(pinFlag, std::string::npos);
    ASSERT_NE(fromAddressFlag, std::string::npos);
    EXPECT_LT(participation, pinFlag);
    const size_t pinFailure = layerMain.find("return VK_ERROR_INITIALIZATION_FAILED;", pinFlag);
    ASSERT_NE(pinFailure, std::string::npos) << "a failed pin must decline the layer";
    EXPECT_NE(finalPresent.find("GetModuleHandleExW(pinFlags, L\"VK_LAYER_CE_overlay.dll\", &layer)"),
              std::string::npos)
        << "the hook must pin the module whose export it caches";
    for (const char* forbidden : {"CreateFileMapping", "OpenFileMapping", "MapViewOfFile", "CreatePipe"}) {
        EXPECT_EQ(finalPresent.find(forbidden), std::string::npos)
            << forbidden << " must not appear in the WSI bridge";
    }

    // The layer publishes at surface create and retires at surface destroy;
    // the destroy hook is what keeps a recycled HWND from staying authorized.
    EXPECT_NE(layerState.find("ce::vulkan_wsi::PublishLiveSurfaceHwnd(window)"), std::string::npos);
    EXPECT_NE(layerState.find("ce::vulkan_wsi::RetireLiveSurfaceHwnd(window)"), std::string::npos);
    EXPECT_NE(layerMain.find("Capture_vkDestroySurfaceKHR"), std::string::npos);
    const size_t destroyHook = layerSwapchain.find("Capture_vkDestroySurfaceKHR(VkInstance instance");
    const size_t unregister = layerSwapchain.find("UnregisterSurface(surface)");
    ASSERT_NE(destroyHook, std::string::npos);
    ASSERT_NE(unregister, std::string::npos);
    EXPECT_LT(destroyHook, unregister);

    // Instance teardown closes the surface lifetime too: vkDestroyInstance
    // implicitly destroys every surface the instance still owns, so
    // UnregisterInstance sweeps the remaining owned surfaces and retires their
    // windows (the create hook records the owning instance for that sweep).
    // Without it, an application that never calls vkDestroySurfaceKHR would
    // leave its HWNDs published as live Vulkan targets until process exit.
    const size_t unregisterInstance = layerState.find("void VulkanLayerState::UnregisterInstance(");
    const size_t instanceSweep = layerState.find("SelectWindowsToRetireOnInstanceDestroy(");
    ASSERT_NE(unregisterInstance, std::string::npos);
    ASSERT_NE(instanceSweep, std::string::npos);
    EXPECT_LT(unregisterInstance, instanceSweep);
    EXPECT_NE(layerState.find(
                  "void VulkanLayerState::RegisterSurface(VkSurfaceKHR surface, HWND window, VkInstance instance)"),
              std::string::npos);
    EXPECT_NE(layerSwapchain.find("RegisterSurface(*pSurface, pCreateInfo->hwnd, instance)"), std::string::npos);
    const std::string surfaceTableHeader =
        ce::test_source::ReadFile(root / "hook" / "present" / "vulkan_wsi_surface_table.h");
    ASSERT_FALSE(surfaceTableHeader.empty());
    EXPECT_NE(surfaceTableHeader.find("SelectWindowsToRetireOnInstanceDestroy"), std::string::npos);

    // The table itself stays allocation-free and wait-free on its read path.
    EXPECT_EQ(tableHeader.find("new "), std::string::npos);
    EXPECT_EQ(tableHeader.find("malloc"), std::string::npos);
    EXPECT_EQ(tableHeader.find("std::mutex"), std::string::npos);
    EXPECT_EQ(tableHeader.find("WaitForSingleObject"), std::string::npos);
}

// The physical Present hook seam is the public umbrella declaration, so the
// wrapper cannot grow a second, competing installer.
TEST(VulkanRendererPolicySourceTest, DxgiSharedPublishesTheSinglePresentInstallSeam) {
    namespace fs = std::filesystem;
    const std::string umbrella =
        ce::test_source::ReadFile(fs::current_path() / "hook" / "present" / "dxgi_shared.h");
    ASSERT_FALSE(umbrella.empty());
    EXPECT_NE(umbrella.find("bool InstallPresentInlineHooks(IDXGISwapChain* pSwapChain);"),
              std::string::npos);
}

TEST(VulkanRendererPolicyTest, D3D9BootstrapRejectsVulkanAndTranslationRuntimes) {
    EXPECT_TRUE(ShouldBootstrapD3D9Hooks(false, false, false, false, false, true));
    EXPECT_FALSE(ShouldBootstrapD3D9Hooks(/*vulkanActive=*/true, false, false, false, false, true));
    EXPECT_FALSE(ShouldBootstrapD3D9Hooks(false, /*nonSystemD3D9Runtime=*/true, false, false, false, true));
    EXPECT_FALSE(ShouldBootstrapD3D9Hooks(false, false, /*hookAlreadyInstalled=*/true, false, false, true));
    EXPECT_FALSE(ShouldBootstrapD3D9Hooks(false, false, false, /*d3d12ActuallyUsed=*/true, false, true));
    EXPECT_FALSE(ShouldBootstrapD3D9Hooks(false, false, false, false, /*d3d11DllLoaded=*/true, true));
    EXPECT_FALSE(ShouldBootstrapD3D9Hooks(false, false, false, false, false, /*d3d9DllLoaded=*/false));
}

TEST(VulkanRendererPolicyTest, TranslationRuntimeSuppressesOnlyUnprovenDX12Bootstrap) {
    EXPECT_TRUE(ShouldSuppressSpeculativeDX12Bootstrap(false, /*nonSystemD3D11Runtime=*/true, false));
    EXPECT_TRUE(ShouldSuppressSpeculativeDX12Bootstrap(false, false, /*nonSystemD3D9Runtime=*/true));
    EXPECT_TRUE(ShouldSuppressSpeculativeDX12Bootstrap(false, false, false, /*vulkanLayerModuleLoaded=*/true))
        << "resident CE Vulkan layer must suppress speculative DX12 bootstrap before first vkCreateSwapchainKHR";
    EXPECT_FALSE(ShouldSuppressSpeculativeDX12Bootstrap(false, false, false, /*vulkanLayerModuleLoaded=*/false));
    EXPECT_FALSE(ShouldSuppressSpeculativeDX12Bootstrap(/*d3d12DeviceCreated=*/true, true, true, true))
        << "confirmed D3D12 device creation wins over speculative suppression";
}

TEST(VulkanRendererPolicyTest, DirectChildRendererInheritsActiveProfileEligibility) {
    EXPECT_TRUE(ShouldEnableVulkanLayerForProfile(
        /*currentProcessWhitelisted=*/false, /*currentParentPid=*/42,
        /*activeSourcePid=*/42, /*profileTargetPid=*/0,
        /*parentProcessWhitelisted=*/true));
    EXPECT_TRUE(ShouldEnableVulkanLayerForProfile(
        /*currentProcessWhitelisted=*/false, /*currentParentPid=*/42,
        /*activeSourcePid=*/0, /*profileTargetPid=*/42,
        /*parentProcessWhitelisted=*/true));
    EXPECT_TRUE(ShouldEnableVulkanLayerForProfile(
        /*currentProcessWhitelisted=*/true, 0, 0, 0, false));
}

TEST(VulkanRendererPolicyTest, VulkanEligibilityInheritanceFailsClosed) {
    EXPECT_FALSE(ShouldEnableVulkanLayerForProfile(false, 0, 42, 0, true));
    EXPECT_FALSE(ShouldEnableVulkanLayerForProfile(false, 41, 42, 0, true));
    EXPECT_FALSE(ShouldEnableVulkanLayerForProfile(false, 41, 0, 42, true));
    EXPECT_FALSE(ShouldEnableVulkanLayerForProfile(false, 42, 42, 42,
                                                   /*parentProcessWhitelisted=*/false));
}

TEST(VulkanRendererPolicyTest, RendererHookEligibilityIsExactAndPreservesParentSource) {
    EXPECT_TRUE(IsPublishedInheritedRenderer(42, 42));
    EXPECT_FALSE(IsPublishedInheritedRenderer(0, 0));
    EXPECT_FALSE(IsPublishedInheritedRenderer(41, 42));

    EXPECT_FALSE(ShouldPublishHookAsSource(/*inheritedRenderer=*/true));
    EXPECT_TRUE(ShouldPublishHookAsSource(/*inheritedRenderer=*/false));
}

TEST(VulkanRendererPolicyTest, ProcessLocalOverridesMoveOnlyAfterRendererPublication) {
    // No claim published yet: ordinary single-process behavior.
    EXPECT_TRUE(ShouldApplyProcessLocalRuntimeOverrides(41, 0, 0));
    // The renderer named by the claim owns them.
    EXPECT_TRUE(ShouldApplyProcessLocalRuntimeOverrides(42, 42, 41));
    // Its own client stands down for it.
    EXPECT_FALSE(ShouldApplyProcessLocalRuntimeOverrides(41, 42, 41));
    // A claim that names no client cannot be scoped, so it keeps suppressing.
    EXPECT_FALSE(ShouldApplyProcessLocalRuntimeOverrides(41, 42, 0));
}

// Regression (Talos 20260829_220520): only the publishing renderer can clear
// its claim, so a renderer terminated without a layer shutdown leaves it set
// for the rest of the CaptureEngine session. The next game read that dead PID
// as "someone else owns the process-local DLSS/Streamline overrides" and
// skipped its own DLL redirect, preload, and indicator - it then loaded its own
// bundled nvngx_dlssd instead of the configured override and NGX CreateFeature
// dereferenced null. A claim only ever speaks for the tree it was published in.
TEST(VulkanRendererPolicyTest, ClaimFromAnotherProcessTreeNeverSuppressesOverrides) {
    constexpr uint32_t kPreviousRendererPid = 12072;  // NvRemixBridge.exe
    constexpr uint32_t kPreviousClientPid = 19796;    // hl2.exe
    constexpr uint32_t kNextGamePid = 164;            // Talos1-Win64-Shipping.exe

    EXPECT_TRUE(ShouldApplyProcessLocalRuntimeOverrides(kNextGamePid, kPreviousRendererPid,
                                                        kPreviousClientPid));
    // The split-renderer case it must keep answering: the previous client is
    // still the only process that stands down for that renderer.
    EXPECT_FALSE(ShouldApplyProcessLocalRuntimeOverrides(kPreviousClientPid, kPreviousRendererPid,
                                                         kPreviousClientPid));
    EXPECT_TRUE(ShouldApplyProcessLocalRuntimeOverrides(kPreviousRendererPid, kPreviousRendererPid,
                                                        kPreviousClientPid));
}

TEST(VulkanRendererPolicyTest, SharedFlagFollowsPublishedDecision) {
    ScopedVulkanPresentFlag restore;
    EXPECT_FALSE(DXGIShared::IsVulkanActive());
    DXGIShared::SetVulkanActiveForDXGIPresentPath(true);
    EXPECT_TRUE(DXGIShared::IsVulkanActive());
    EXPECT_TRUE(DXGIShared::ShouldBypassSwapchainCreateForVulkan("unit test"));
    DXGIShared::SetVulkanActiveForDXGIPresentPath(false);
    EXPECT_FALSE(DXGIShared::IsVulkanActive());
    EXPECT_FALSE(DXGIShared::ShouldBypassSwapchainCreateForVulkan("unit test"));
}

TEST(VulkanRendererPolicySourceTest, HookInstallPublishesTheSharedDecision) {
    namespace fs = std::filesystem;
    const fs::path installSource = fs::current_path() / "hook" / "runtime" / "main_install.cpp";
    ASSERT_TRUE(fs::exists(installSource));
    const std::string source = ce::test_source::ReadFile(installSource);
    ASSERT_FALSE(source.empty());

    const size_t decision = source.find("shouldTreatVulkanActive");
    const size_t publish =
        source.find("DXGIShared::SetVulkanActiveForDXGIPresentPath(s_vulkanActive)");
    ASSERT_NE(decision, std::string::npos);
    ASSERT_NE(publish, std::string::npos);
    EXPECT_LT(decision, publish);
}

TEST(VulkanRendererPolicySourceTest, VulkanOwnershipSuppressesEarlyAndResidualD3DHooks) {
    namespace fs = std::filesystem;
    const std::string dllMain = ce::test_source::ReadFile(fs::current_path() / "hook" / "runtime" / "main_dllmain.cpp");
    const std::string hookThread = ce::test_source::ReadFile(fs::current_path() / "hook" / "runtime" / "main_hookthread.cpp");
    const std::string create =
        ce::test_source::ReadFile(fs::current_path() / "hook" / "d3d12" / "dx12_hook_swapchain_create.cpp");
    const std::string deep =
        ce::test_source::ReadFile(fs::current_path() / "hook" / "d3d12" / "dx12_hook_swapchain_tracking.cpp");
    const std::string dx11 =
        ce::test_source::ReadFile(fs::current_path() / "hook" / "d3d11" / "dx11_hook_detours.cpp");
    const std::string wrappers =
        ce::test_source::ReadFile(fs::current_path() / "hook" / "wrappers" / "dxgi_factory_wrap.cpp");
    const std::string install =
        ce::test_source::ReadFile(fs::current_path() / "hook" / "runtime" / "main_install.cpp");
    ASSERT_FALSE(dllMain.empty());
    ASSERT_FALSE(hookThread.empty());
    ASSERT_FALSE(create.empty());
    ASSERT_FALSE(deep.empty());
    ASSERT_FALSE(dx11.empty());
    ASSERT_FALSE(wrappers.empty());
    ASSERT_FALSE(install.empty());

    EXPECT_NE(dllMain.find("ShouldInstallEarlyD3DDXGIHooks"), std::string::npos);
    const size_t earlyInstall = hookThread.find("InstallGlobalVTableHooks();");
    const size_t earlyPolicy = hookThread.find("ShouldInstallEarlyD3DDXGIHooks");
    ASSERT_NE(earlyInstall, std::string::npos);
    ASSERT_NE(earlyPolicy, std::string::npos);
    EXPECT_LT(earlyPolicy, earlyInstall);
    EXPECT_NE(create.find("ShouldBypassSwapchainCreateForVulkan"), std::string::npos);
    EXPECT_NE(deep.find("ShouldBypassSwapchainCreateForVulkan"), std::string::npos);
    EXPECT_NE(create.find("ShouldBypassSwapchainCreateForVulkan(\"DetourCreateSwapChainGlobal\")"), std::string::npos);
    EXPECT_NE(create.find("ShouldBypassSwapchainCreateForVulkan(\"DetourCreateSwapChainForHwndGlobal\")"),
              std::string::npos);
    EXPECT_NE(dx11.find("ShouldBypassSwapchainCreateForVulkan"), std::string::npos);
    EXPECT_NE(wrappers.find("ShouldBypassSwapchainCreateForVulkan"), std::string::npos);
    EXPECT_NE(install.find("if (!s_vulkanActive && !g_DX8Hook"), std::string::npos);
    EXPECT_NE(install.find("if (!s_vulkanActive && !g_OpenGLHook"), std::string::npos);
}

TEST(VulkanRendererPolicySourceTest, VulkanLayerOwnsTranslatedD3D9FinalPresentation) {
    namespace fs = std::filesystem;
    const std::string install = ce::test_source::ReadFile(fs::current_path() / "hook" / "runtime" / "main_install.cpp");
    const std::string present =
        ce::test_source::ReadFile(fs::current_path() / "hook" / "vulkan_layer" / "vulkan_layer_present.cpp");
    const std::string dx9Helpers =
        ce::test_source::ReadFile(fs::current_path() / "hook" / "d3d9" / "dx9_hook_helpers.cpp");
    const std::string dx9Wrapper =
        ce::test_source::ReadFile(fs::current_path() / "hook" / "wrappers" / "d3d9_device_wrap.cpp");
    ASSERT_FALSE(install.empty());
    ASSERT_FALSE(present.empty());
    ASSERT_FALSE(dx9Helpers.empty());
    ASSERT_FALSE(dx9Wrapper.empty());

    EXPECT_NE(install.find("ShouldBootstrapD3D9Hooks"), std::string::npos);
    EXPECT_NE(install.find("ShouldSuppressSpeculativeDX12Bootstrap"), std::string::npos);
    EXPECT_EQ(present.find("preferDX9Path"), std::string::npos);
    EXPECT_EQ(present.find("skipping Vulkan present-time overlay"), std::string::npos);
    EXPECT_EQ(dx9Helpers.find("keeping DX9 present path active"), std::string::npos);
    EXPECT_NE(dx9Wrapper.find("ShouldSkipDX9PresentForVulkan"), std::string::npos);
}

TEST(VulkanRendererPolicySourceTest, LayerEligibilityFollowsOnlyThePublishedWhitelistedParent) {
    namespace fs = std::filesystem;
    // The negotiation gate and the full layer share one eligibility unit.
    const std::string participation = ce::test_source::ReadFile(fs::current_path() / "hook" / "vulkan_layer" /
                                                                "layer_participation.cpp");
    const std::string ipc =
        ce::test_source::ReadFile(fs::current_path() / "hook" / "vulkan_layer" / "layer_ipc.cpp");
    const std::string main =
        ce::test_source::ReadFile(fs::current_path() / "hook" / "vulkan_layer" / "layer_main.cpp");
    const std::string injectHost =
        ce::test_source::ReadFile(fs::current_path() / "captureengine" / "injection" / "inject_main.cpp");
    ASSERT_FALSE(participation.empty());
    ASSERT_FALSE(ipc.empty());
    ASSERT_FALSE(main.empty());
    ASSERT_FALSE(injectHost.empty());

    EXPECT_NE(participation.find("CreateToolhelp32Snapshot"), std::string::npos);
    EXPECT_NE(participation.find("sharedMemory->GetSourcePid()"), std::string::npos);
    EXPECT_NE(participation.find("info->GetProfileTargetPid()"), std::string::npos);
    EXPECT_NE(participation.find("EvaluatePublishedProcess(info, parentName, parentPath.c_str())"),
              std::string::npos);
    EXPECT_NE(participation.find("ShouldEnableVulkanLayerForProfile"), std::string::npos);
    EXPECT_NE(ipc.find("EvaluateHostEligibility(info, g_ProcessName)"), std::string::npos);
    EXPECT_NE(main.find("DecideParticipation(processName)"), std::string::npos);
    EXPECT_EQ(participation.find("NvRemixBridge"), std::string::npos);
    const size_t publishTarget = injectHost.find("SetProfileTargetPid(targetPid)");
    const size_t publishConfig = injectHost.find("PublishResolvedConfigForTarget(pSharedMem, processName");
    ASSERT_NE(publishTarget, std::string::npos);
    ASSERT_NE(publishConfig, std::string::npos);
    EXPECT_LT(publishTarget, publishConfig);
    EXPECT_EQ(ipc.find("NvRemixBridge"), std::string::npos);
    EXPECT_EQ(main.find("NvRemixBridge"), std::string::npos);
    EXPECT_EQ(injectHost.find("NvRemixBridge"), std::string::npos);
}

TEST(VulkanRendererPolicySourceTest, InheritedRendererBootstrapsRuntimeOverridesBeforeVulkan) {
    namespace fs = std::filesystem;
    const fs::path root = fs::current_path();
    const std::string layerIpc =
        ce::test_source::ReadFile(root / "hook" / "vulkan_layer" / "layer_ipc.cpp");
    const std::string layerBootstrap = ce::test_source::ReadFile(
        root / "hook" / "vulkan_layer" / "layer_renderer_bootstrap.cpp");
    const std::string hookBootstrap =
        ce::test_source::ReadFile(root / "hook" / "runtime" / "main_renderer_bootstrap.cpp");
    const std::string hookThread =
        ce::test_source::ReadFile(root / "hook" / "runtime" / "main_hookthread.cpp");
    ASSERT_FALSE(layerIpc.empty());
    ASSERT_FALSE(layerBootstrap.empty());
    ASSERT_FALSE(hookBootstrap.empty());
    ASSERT_FALSE(hookThread.empty());

    const size_t publish = layerIpc.find("inheritedRendererClaim.store");
    const size_t bootstrap = layerIpc.find("LayerBootstrapInheritedRendererHook()", publish);
    ASSERT_NE(publish, std::string::npos);
    ASSERT_NE(bootstrap, std::string::npos);
    EXPECT_LT(publish, bootstrap);
    // The claim must carry the client it was proven against, and the hook-side
    // gate must consume both halves. Publishing the renderer PID alone is what
    // let a dead claim silence the next game's runtime overrides.
    EXPECT_NE(layerIpc.find("MakeClaim(GetCurrentProcessId()"), std::string::npos);
    EXPECT_NE(layerIpc.find("inheritedParentPid)"), std::string::npos);
    EXPECT_NE(hookBootstrap.find("ce::inherited_renderer::ClientPid(claim)"), std::string::npos);
    EXPECT_NE(hookBootstrap.find("ce::inherited_renderer::RendererPid(claim)"), std::string::npos);
    EXPECT_NE(layerBootstrap.find("capture_hook_x64.dll"), std::string::npos);
    EXPECT_NE(layerBootstrap.find("CE_WaitForInheritedRendererBootstrap"), std::string::npos);
    // The load goes through the project's secure loader, which pins the search
    // to the DLL's own directory and System32 (never the current directory or PATH).
    EXPECT_NE(layerBootstrap.find("LoadLibraryFromSecurePath"), std::string::npos);
    const std::string secureLoader =
        ce::test_source::ReadFile(root / "common" / "platform" / "secure_dll_loading.cpp");
    EXPECT_NE(secureLoader.find("LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR"), std::string::npos);
    EXPECT_NE(secureLoader.find("LOAD_LIBRARY_SEARCH_SYSTEM32"), std::string::npos);
    EXPECT_NE(hookBootstrap.find("shared.dlssSrDllPath"), std::string::npos);
    EXPECT_NE(hookBootstrap.find("shared.streamlineDllPath"), std::string::npos);
    EXPECT_NE(hookBootstrap.find("shared.dlssDebugOverlay"), std::string::npos);
    EXPECT_NE(hookThread.find("CompleteInheritedRendererBootstrap(true)"), std::string::npos);
    EXPECT_NE(hookThread.find("ShouldPublishHookAsSource"), std::string::npos);

    EXPECT_EQ(layerIpc.find("NvRemixBridge"), std::string::npos);
    EXPECT_EQ(layerBootstrap.find("NvRemixBridge"), std::string::npos);
    EXPECT_EQ(hookBootstrap.find("NvRemixBridge"), std::string::npos);
}

// Late injection wakes the resident Vulkan layer only after CaptureEngine
// signals its per-PID reactivation event, which lands after the hook thread has
// already weighed D3D evidence. If the "not Vulkan" decision latched
// permanently, the DXGI present/resize path would keep doing CE work for the
// rest of the process while the layer owns presentation. Layer ownership — and
// only layer ownership — must re-open the evaluation; re-opening on plain
// vulkan-1.dll presence would restore the RoboCop DX12 regression.
TEST(VulkanRendererPolicySourceTest, LayerOwnershipReopensTheLatchedVulkanDecision) {
    namespace fs = std::filesystem;
    const fs::path installSource = fs::current_path() / "hook" / "runtime" / "main_install.cpp";
    ASSERT_TRUE(fs::exists(installSource));
    const std::string source = ce::test_source::ReadFile(installSource);
    ASSERT_FALSE(source.empty());

    const size_t ownershipRead = source.find("vulkanLayerOwned =");
    const size_t gate = source.find("if (!s_checkedForVulkan || s_vulkanActive || vulkanLayerOwned)");
    ASSERT_NE(ownershipRead, std::string::npos);
    ASSERT_NE(gate, std::string::npos)
        << "the latch must re-open on established Vulkan layer ownership";
    // Ownership has to be sampled before the gate, otherwise the gate can only
    // ever observe the previous tick's value.
    EXPECT_LT(ownershipRead, gate);
    EXPECT_NE(source.find("IsVulkanLayerOwnedByProcess(currentPid)"), std::string::npos);
    EXPECT_NE(source.find("IsVulkanPresentRecentForProcess("), std::string::npos);
    EXPECT_NE(source.find("ignoring unrelated Vulkan claim"), std::string::npos);
    EXPECT_EQ(source.find("vulkanLayerActive"), std::string::npos);

    // Module presence must stay inside the gate, never a re-entry condition.
    const size_t moduleProbe = source.find("GetModuleHandleW(L\"vulkan-1.dll\")");
    ASSERT_NE(moduleProbe, std::string::npos);
    EXPECT_LT(gate, moduleProbe);
}

TEST(VulkanRendererPolicySourceTest, PresentGateConsultsScopedClaimNotModulePresence) {
    namespace fs = std::filesystem;
    const fs::path sharedSource = fs::current_path() / "hook" / "present" / "dxgi_shared.cpp";
    ASSERT_TRUE(fs::exists(sharedSource));
    const std::string source = ce::test_source::ReadFile(sharedSource);
    ASSERT_FALSE(source.empty());

    // The one-shot module-presence latch is gone; IsVulkanActive reads the
    // evidence-based flag published by CheckAndInstallHooks.
    EXPECT_NE(source.find("bool IsVulkanActive()"), std::string::npos);
    EXPECT_NE(source.find("s_dxgiVulkanActive.load"), std::string::npos);
    EXPECT_EQ(source.find("GetModuleHandleW(L\"vulkan-1.dll\")"), std::string::npos);

    const fs::path routingSource =
        fs::current_path() / "hook" / "present" / "dxgi_shared_present_routing.cpp";
    ASSERT_TRUE(fs::exists(routingSource));
    const std::string routing = ce::test_source::ReadFile(routingSource);
    ASSERT_FALSE(routing.empty());
    EXPECT_NE(routing.find("if (IsVulkanActive())"), std::string::npos);

    const fs::path dx12MainSource = fs::current_path() / "hook" / "d3d12" / "dx12_hook_main.cpp";
    ASSERT_TRUE(fs::exists(dx12MainSource));
    const std::string dx12Main = ce::test_source::ReadFile(dx12MainSource);
    ASSERT_FALSE(dx12Main.empty());
    EXPECT_NE(dx12Main.find("if (DXGIShared::IsVulkanActive())"), std::string::npos);
    EXPECT_EQ(dx12Main.find("GetModuleHandleW(L\"vulkan-1.dll\")"), std::string::npos);

    const fs::path dx11Source = fs::current_path() / "hook" / "d3d11" / "dx11_hook.cpp";
    ASSERT_TRUE(fs::exists(dx11Source));
    const std::string dx11 = ce::test_source::ReadFile(dx11Source);
    ASSERT_FALSE(dx11.empty());
    EXPECT_NE(dx11.find("if (DXGIShared::IsVulkanActive())"), std::string::npos);
    EXPECT_EQ(dx11.find("GetModuleHandleW(L\"vulkan-1.dll\")"), std::string::npos);
}

TEST(VulkanRendererPolicySourceTest, LayerClaimsVulkanAndReadsProcessOwnedDlssState) {
    namespace fs = std::filesystem;
    const fs::path root = fs::current_path();
    const std::string layerIpc =
        ce::test_source::ReadFile(root / "hook" / "vulkan_layer" / "layer_ipc.cpp");
    const std::string layerPresent =
        ce::test_source::ReadFile(root / "hook" / "vulkan_layer" / "vulkan_layer_present.cpp");
    const std::string finalOutputCapture =
        ce::test_source::ReadFile(root / "hook" / "vulkan_layer" / "vulkan_final_output_capture.cpp");
    const std::string fgDetection =
        ce::test_source::ReadFile(root / "hook" / "fg" / "fg_detection.cpp");

    EXPECT_NE(layerIpc.find("PublishVulkanLayerClaim(rendererPid, g_presentationClientPid)"), std::string::npos);
    EXPECT_NE(layerIpc.find("ReleaseVulkanLayerClaim(GetCurrentProcessId())"), std::string::npos);
    EXPECT_NE(layerPresent.find("ReadSharedFinalOutputPublication(shm)"), std::string::npos);
    EXPECT_NE(finalOutputCapture.find("ReadFGStateForProcess(GetCurrentProcessId(), claim)"),
              std::string::npos);
    EXPECT_NE(layerPresent.find("DLSS FG publication ignored"), std::string::npos);
    const size_t publication = fgDetection.find("void FGCompatibility::PublishDLSSFGSharedState()");
    ASSERT_NE(publication, std::string::npos);
    const size_t layerGuard = fgDetection.find("#ifndef VK_LAYER_CE_OVERLAY", publication);
    ASSERT_NE(layerGuard, std::string::npos);
    const size_t write = fgDetection.find("layout->dlssState.PublishFGState(", layerGuard);
    ASSERT_NE(write, std::string::npos);
    EXPECT_LT(write, fgDetection.find("#endif", layerGuard));
}

TEST(VulkanRendererPolicySourceTest, DeviceLossStopsOverlayWorkAndSkipsIdleWait) {
    namespace fs = std::filesystem;
    const fs::path root = fs::current_path();
    const std::string render = ce::test_source::ReadFile(
        root / "hook" / "vulkan_layer" / "layer_overlay_render.cpp");
    const std::string lifecycle = ce::test_source::ReadFile(
        root / "hook" / "vulkan_layer" / "layer_overlay.cpp");

    const size_t earlyGate = render.find("if (state.deviceLost)");
    const size_t slotProbe = render.find("ChooseSubmissionSlotAvoidingStranded(");
    ASSERT_NE(earlyGate, std::string::npos);
    ASSERT_NE(slotProbe, std::string::npos);
    EXPECT_LT(earlyGate, slotProbe);
    EXPECT_NE(render.find("probeFailure == VK_ERROR_DEVICE_LOST"), std::string::npos);
    EXPECT_NE(render.find("all further overlay GPU work is disabled"), std::string::npos);
    EXPECT_NE(lifecycle.find("if (!state.deviceLost)"), std::string::npos);
    EXPECT_NE(lifecycle.find("skipping device-idle wait during cleanup"), std::string::npos);
}

// After another game ended, the one the user returns to names itself again; one in the background does not.
TEST(VulkanRendererPolicyTest, TheHookedGameInFrontClaimsAVacantSource) {
    using ce::vulkan_renderer_policy::ShouldClaimVacantSource;
    EXPECT_TRUE(ShouldClaimVacantSource(false, 4000, 4000));
    EXPECT_FALSE(ShouldClaimVacantSource(false, 5000, 4000));
    EXPECT_FALSE(ShouldClaimVacantSource(true, 4000, 4000)) << "a split renderer's client publishes nothing";
    EXPECT_FALSE(ShouldClaimVacantSource(false, 0, 0));
}

TEST(VulkanRendererPolicySourceTest, FifoIsAppliedBeforeStreamlineDlssgSeesSwapchainCreation) {
    namespace fs = std::filesystem;
    const fs::path installSource = fs::current_path() / "hook" / "streamline" / "streamline_hook_install.cpp";
    const fs::path layerSource = fs::current_path() / "hook" / "vulkan_layer" / "vulkan_layer_swapchain.cpp";
    ASSERT_TRUE(fs::exists(installSource));
    ASSERT_TRUE(fs::exists(layerSource));

    const std::string install = ce::test_source::ReadFile(installSource);
    const std::string layer = ce::test_source::ReadFile(layerSource);
    ASSERT_FALSE(install.empty());
    ASSERT_FALSE(layer.empty());

    EXPECT_NE(install.find("Hooked_Streamline_vkCreateSwapchainKHR"), std::string::npos);
    EXPECT_NE(install.find("GetProcAddress(module, \"vkCreateSwapchainKHR\")"), std::string::npos);
    EXPECT_NE(install.find("ResolveVulkanFifoPresentModeOverride"), std::string::npos);
    EXPECT_NE(install.find("before Streamline DLSS-G hooks"), std::string::npos);
    EXPECT_NE(install.find("coreHookBatch.Queue("), std::string::npos);
    EXPECT_NE(layer.find("modifiedCI.presentMode = desiredMode"), std::string::npos)
        << "the Streamline proxy hook and the downstream Vulkan layer are both required";
    EXPECT_NE(layer.find("driver returned: %d (presentMode=%d"), std::string::npos)
        << "runtime logs must prove which mode reached the downstream Vulkan call";
}
