#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstring>

#include "hook/ffx/ffx_cached_pointer_router.h"
#include "hook/ffx/ffx_hook.h"
#include "hook/ffx/ffx_api_parsing.h"
#include "hook/fg/fg_detection.h"

namespace {

void DummyFFXDetour() {}
void OtherDummyFFXDetour() {}

template <size_t N>
void FillInlineDetourSnapshot(std::array<unsigned char, N>& snapshot, const void* target, const void* detour) {
    snapshot.fill(0);
#ifdef _WIN64
    static_assert(N >= 14);
    snapshot[0] = 0xFF;
    snapshot[1] = 0x25;
    std::memcpy(snapshot.data() + 6, reinterpret_cast<const void*>(&detour), sizeof(detour));
#else
    static_assert(N >= 5);
    snapshot[0] = 0xE9;
    const auto* targetBytes = reinterpret_cast<const std::uint8_t*>(target);
    const auto* detourBytes = reinterpret_cast<const std::uint8_t*>(detour);
    const int32_t relativeTarget = static_cast<int32_t>(detourBytes - (targetBytes + 5));
    std::memcpy(snapshot.data() + 1, &relativeTarget, sizeof(relativeTarget));
#endif
}

TEST(FFXApiParsingTest, RecognizesEnabledFrameGenerationConfigure) {
    ce::ffx_api::ConfigureDescFrameGeneration desc{};
    desc.header.type = ce::ffx_api::kConfigureDescTypeFrameGeneration;
    desc.frameGenerationEnabled = true;
    desc.frameID = 42;

    const auto parsed = ce::ffx_api::ParseFrameGenerationConfigureState(&desc.header);
    EXPECT_TRUE(parsed.recognized);
    EXPECT_TRUE(parsed.enabled);
    EXPECT_EQ(parsed.frameId, 42u);
}

TEST(FFXApiParsingTest, RecognizesDisabledFrameGenerationConfigure) {
    ce::ffx_api::ConfigureDescFrameGeneration desc{};
    desc.header.type = ce::ffx_api::kConfigureDescTypeFrameGeneration;
    desc.frameGenerationEnabled = false;
    desc.frameID = 77;

    const auto parsed = ce::ffx_api::ParseFrameGenerationConfigureState(&desc.header);
    EXPECT_TRUE(parsed.recognized);
    EXPECT_FALSE(parsed.enabled);
    EXPECT_EQ(parsed.frameId, 77u);
}

TEST(FFXApiParsingTest, IgnoresNonFrameGenerationConfigure) {
    ce::ffx_api::ApiHeader desc{};
    desc.type = ce::ffx_api::MakeEffectSubId(ce::ffx_api::kEffectIdFrameGenerationSwapchain, 0x08u);

    const auto parsed = ce::ffx_api::ParseFrameGenerationConfigureState(&desc);
    EXPECT_FALSE(parsed.recognized);
    EXPECT_FALSE(parsed.enabled);
    EXPECT_EQ(parsed.frameId, 0u);
}

TEST(FFXApiParsingTest, ConfigureTypeRemainsDistinctFromCreateContextType) {
    EXPECT_NE(ce::ffx_api::kConfigureDescTypeFrameGeneration,
              ce::ffx_api::MakeEffectSubId(ce::ffx_api::kEffectIdFrameGeneration, 0x01u));
}

TEST(FFXApiParsingTest, ClassifiesGenericFrameGenerationBackendFromCreateChain) {
    ce::ffx_api::ApiHeader create{};
    create.type = ce::ffx_api::MakeEffectSubId(ce::ffx_api::kEffectIdFrameGeneration, 0x01u);
    ce::ffx_api::ApiHeader backend{};
    create.pNext = &backend;

    backend.type = ce::ffx_api::kCreateContextDescTypeBackendVulkan;
    EXPECT_EQ(ce::ffx_api::ParseCreateContextBackend(&create), ce::ffx_api::BackendApi::kVulkan);
    EXPECT_FALSE(ce::ffx_api::ShouldUseDX12FrameGenerationInterop(ce::ffx_api::ParseCreateContextBackend(&create)));

    backend.type = ce::ffx_api::kCreateContextDescTypeBackendDX12;
    EXPECT_EQ(ce::ffx_api::ParseCreateContextBackend(&create), ce::ffx_api::BackendApi::kDX12);
    EXPECT_TRUE(ce::ffx_api::ShouldUseDX12FrameGenerationInterop(ce::ffx_api::ParseCreateContextBackend(&create)));

    backend.type = ce::ffx_api::kCreateContextDescTypeBackendVulkanModern;
    EXPECT_EQ(ce::ffx_api::ParseCreateContextBackend(&create), ce::ffx_api::BackendApi::kVulkan);
}

TEST(FFXApiParsingTest, ClassifiesBackendSpecificFrameGenerationSwapchainFamilies) {
    ce::ffx_api::ApiHeader dx12Swapchain{};
    dx12Swapchain.type = ce::ffx_api::kCreateContextDescTypeFrameGenerationSwapChainWrapDX12;
    EXPECT_EQ(ce::ffx_api::ParseCreateContextBackend(&dx12Swapchain), ce::ffx_api::BackendApi::kDX12);

    ce::ffx_api::ApiHeader vulkanSwapchain{};
    vulkanSwapchain.type = ce::ffx_api::MakeEffectSubId(ce::ffx_api::kEffectIdFrameGenerationSwapchainVulkan, 0x01u);
    EXPECT_EQ(ce::ffx_api::ParseCreateContextBackend(&vulkanSwapchain), ce::ffx_api::BackendApi::kVulkan);
    EXPECT_TRUE(ce::ffx_api::IsFrameGenerationEffectType(vulkanSwapchain.type));
}

TEST(FFXApiParsingTest, UnknownBackendPreservesLegacyDX12Interop) {
    ce::ffx_api::ApiHeader create{};
    create.type = ce::ffx_api::MakeEffectSubId(ce::ffx_api::kEffectIdFrameGeneration, 0x01u);

    EXPECT_EQ(ce::ffx_api::ParseCreateContextBackend(&create), ce::ffx_api::BackendApi::kUnknown);
    EXPECT_TRUE(ce::ffx_api::ShouldUseDX12FrameGenerationInterop(ce::ffx_api::ParseCreateContextBackend(&create)));
}

TEST(FFXApiParsingTest, ParsesAllDX12FrameGenerationSwapChainCreationQueues) {
    void* wrapSwapChain = reinterpret_cast<void*>(0x1100);
    ce::ffx_api::CreateContextDescFrameGenerationSwapChainWrapDX12 wrap{};
    wrap.header.type = ce::ffx_api::kCreateContextDescTypeFrameGenerationSwapChainWrapDX12;
    wrap.swapChain = &wrapSwapChain;
    wrap.gameQueue = reinterpret_cast<void*>(0x1200);

    const auto parsedWrap = ce::ffx_api::ParseFrameGenerationSwapChainCreateState(&wrap.header);
    EXPECT_TRUE(parsedWrap.recognized);
    EXPECT_EQ(parsedWrap.swapChainOutput, &wrapSwapChain);
    EXPECT_EQ(parsedWrap.gameQueue, wrap.gameQueue);

    void* newSwapChain = nullptr;
    ce::ffx_api::CreateContextDescFrameGenerationSwapChainNewDX12 createNew{};
    createNew.header.type = ce::ffx_api::kCreateContextDescTypeFrameGenerationSwapChainNewDX12;
    createNew.swapChain = &newSwapChain;
    createNew.gameQueue = reinterpret_cast<void*>(0x2200);

    const auto parsedNew = ce::ffx_api::ParseFrameGenerationSwapChainCreateState(&createNew.header);
    EXPECT_TRUE(parsedNew.recognized);
    EXPECT_EQ(parsedNew.swapChainOutput, &newSwapChain);
    EXPECT_EQ(parsedNew.gameQueue, createNew.gameQueue);

    void* hwndSwapChain = nullptr;
    ce::ffx_api::CreateContextDescFrameGenerationSwapChainForHwndDX12 createForHwnd{};
    createForHwnd.header.type = ce::ffx_api::kCreateContextDescTypeFrameGenerationSwapChainForHwndDX12;
    createForHwnd.swapChain = &hwndSwapChain;
    createForHwnd.gameQueue = reinterpret_cast<void*>(0x3200);

    const auto parsedForHwnd = ce::ffx_api::ParseFrameGenerationSwapChainCreateState(&createForHwnd.header);
    EXPECT_TRUE(parsedForHwnd.recognized);
    EXPECT_EQ(parsedForHwnd.swapChainOutput, &hwndSwapChain);
    EXPECT_EQ(parsedForHwnd.gameQueue, createForHwnd.gameQueue);
}

TEST(FFXApiParsingTest, IgnoresNonSwapChainCreateDescriptors) {
    ce::ffx_api::ApiHeader versionQuery{};
    versionQuery.type = ce::ffx_api::MakeEffectSubId(ce::ffx_api::kEffectIdFrameGenerationSwapchain, 0x0bu);

    const auto parsed = ce::ffx_api::ParseFrameGenerationSwapChainCreateState(&versionQuery);
    EXPECT_FALSE(parsed.recognized);
    EXPECT_EQ(parsed.swapChainOutput, nullptr);
    EXPECT_EQ(parsed.gameQueue, nullptr);
}

TEST(FFXCachedPointerRouterTest, MatchesOnlyExactLiveOriginalExportPointers) {
    ce::ffx_cached_pointer_router::Route routes[] = {
        {"ffxCreateContext", reinterpret_cast<void*>(0x1000), reinterpret_cast<void*>(0x2000)},
        {"ffxConfigure", reinterpret_cast<void*>(0x3000), reinterpret_cast<void*>(0x4000)},
        {"invalid", nullptr, reinterpret_cast<void*>(0x5000)},
        {"identity", reinterpret_cast<void*>(0x6000), reinterpret_cast<void*>(0x6000)},
    };

    EXPECT_EQ(ce::ffx_cached_pointer_router::detail::FindMatchingRoute(reinterpret_cast<void*>(0x1000), routes,
                                                                       _countof(routes)),
              0);
    EXPECT_EQ(ce::ffx_cached_pointer_router::detail::FindMatchingRoute(reinterpret_cast<void*>(0x3000), routes,
                                                                       _countof(routes)),
              1);
    EXPECT_EQ(ce::ffx_cached_pointer_router::detail::FindMatchingRoute(reinterpret_cast<void*>(0x6000), routes,
                                                                       _countof(routes)),
              -1);
    EXPECT_EQ(ce::ffx_cached_pointer_router::detail::FindMatchingRoute(reinterpret_cast<void*>(0x7000), routes,
                                                                       _countof(routes)),
              -1);
}

TEST(FFXCachedPointerRouterTest, ScansOnlyWritableNonExecutablePersistentSections) {
    EXPECT_TRUE(ce::ffx_cached_pointer_router::detail::IsWritableNonExecutableSection(IMAGE_SCN_MEM_READ |
                                                                                      IMAGE_SCN_MEM_WRITE));
    EXPECT_FALSE(ce::ffx_cached_pointer_router::detail::IsWritableNonExecutableSection(
        IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE | IMAGE_SCN_MEM_EXECUTE));
    EXPECT_FALSE(ce::ffx_cached_pointer_router::detail::IsWritableNonExecutableSection(IMAGE_SCN_MEM_READ));
    EXPECT_FALSE(ce::ffx_cached_pointer_router::detail::IsWritableNonExecutableSection(
        IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE | IMAGE_SCN_MEM_DISCARDABLE));
}

TEST(FFXApiParsingTest, PresentCallbackParsingExposesRuntimeCompositionSurface) {
    ce::ffx_api::CallbackDescFrameGenerationPresent desc{};
    desc.header.type = ce::ffx_api::kCallbackDescTypeFrameGenerationPresent;
    desc.device = reinterpret_cast<void*>(0x1234);
    desc.commandList = reinterpret_cast<void*>(0x5678);
    desc.outputSwapChainBuffer.resource = reinterpret_cast<void*>(0x9abc);
    desc.currentBackBuffer.resource = reinterpret_cast<void*>(0xdef0);
    desc.currentUI.resource = reinterpret_cast<void*>(0x1111);
    desc.isGeneratedFrame = true;
    desc.frameID = 99;

    EXPECT_EQ(desc.header.type, ce::ffx_api::kCallbackDescTypeFrameGenerationPresent);
    EXPECT_EQ(desc.device, reinterpret_cast<void*>(0x1234));
    EXPECT_EQ(desc.commandList, reinterpret_cast<void*>(0x5678));
    EXPECT_EQ(desc.outputSwapChainBuffer.resource, reinterpret_cast<void*>(0x9abc));
    EXPECT_TRUE(desc.isGeneratedFrame);
    EXPECT_EQ(desc.frameID, 99u);
}

TEST(FFXApiParsingTest, PresentCallbackPremulAlphaDefaultsFalseWithoutExtension) {
    ce::ffx_api::CallbackDescFrameGenerationPresent desc{};
    desc.header.type = ce::ffx_api::kCallbackDescTypeFrameGenerationPresent;

    EXPECT_FALSE(ce::ffx_api::ResolvePresentCallbackUsePremulAlpha(&desc));
}

TEST(FFXApiParsingTest, PresentCallbackPremulAlphaReadsLinkedExtension) {
    ce::ffx_api::CallbackDescFrameGenerationPresent desc{};
    desc.header.type = ce::ffx_api::kCallbackDescTypeFrameGenerationPresent;
    ce::ffx_api::CallbackDescFrameGenerationPresentPremulAlpha premul{};
    premul.header.type = ce::ffx_api::kCallbackDescTypeFrameGenerationPresentPremulAlpha;
    premul.usePremulAlpha = true;
    desc.header.pNext = &premul.header;

    EXPECT_TRUE(ce::ffx_api::ResolvePresentCallbackUsePremulAlpha(&desc));
}

TEST(FFXApiParsingTest, OfficialAMDFFXRuntimeModulesSkipInlineJumpsButArmConfigureFallback) {
    EXPECT_TRUE(ce::ffx_api::IsOfficialAMDFFXRuntimeModuleName("amd_fidelityfx_dx12.dll"));
    EXPECT_TRUE(
        ce::ffx_api::IsOfficialAMDFFXRuntimeModuleName("C:\\Games\\GTAV\\amd_fidelityfx_framegeneration_dx12.dll"));
    EXPECT_TRUE(ce::ffx_api::IsOfficialAMDFFXRuntimeModuleName("AMD_FidelityFX_FG.dll"));
    EXPECT_TRUE(ce::ffx_api::IsOfficialAMDFFXRuntimeModuleName(
        "C:\\WINDOWS\\System32\\DriverStore\\FileRepository\\u0206168.inf_amd64_1fdbc918cb04eef5\\B026806\\amdxcffx64.dll"));
    EXPECT_FALSE(ce::ffx_api::IsOfficialAMDFFXRuntimeModuleName(
        "C:\\WINDOWS\\System32\\DriverStore\\FileRepository\\u0206168.inf_amd64_1fdbc918cb04eef5\\B026806\\amdxc64.dll"));

    EXPECT_FALSE(ce::ffx_api::ShouldInlineHookFFXExportsForModule("amd_fidelityfx_dx12.dll"));
    EXPECT_FALSE(
        ce::ffx_api::ShouldInlineHookFFXExportsForModule("C:\\Games\\GTAV\\amd_fidelityfx_framegeneration_dx12.dll"));
    EXPECT_FALSE(ce::ffx_api::ShouldInlineHookFFXExportsForModule("amdxcffx64.dll"));
    EXPECT_TRUE(ce::ffx_api::ShouldPatchFFXImportsForModule("amd_fidelityfx_dx12.dll"));
    EXPECT_TRUE(
        ce::ffx_api::ShouldPatchFFXImportsForModule("C:\\Games\\GTAV\\amd_fidelityfx_framegeneration_dx12.dll"));
    EXPECT_TRUE(ce::ffx_api::ShouldArmProtectedOfficialFFXConfigureBreakpoint("amd_fidelityfx_dx12.dll"));
    EXPECT_TRUE(ce::ffx_api::ShouldArmProtectedOfficialFFXConfigureBreakpoint(
        "C:\\Games\\Talos\\amd_fidelityfx_framegeneration_dx12.dll"));
    EXPECT_TRUE(ce::ffx_api::ShouldArmProtectedOfficialFFXConfigureBreakpoint("AMD_FidelityFX_FG.dll"));
    EXPECT_FALSE(ce::ffx_api::ShouldArmProtectedOfficialFFXConfigureBreakpoint("amdxcffx64.dll"));
    EXPECT_FALSE(ce::ffx_api::ShouldInlineHookFFXExportsForModule(nullptr));
    EXPECT_FALSE(ce::ffx_api::ShouldPatchFFXImportsForModule(nullptr));
    EXPECT_FALSE(ce::ffx_api::ShouldArmProtectedOfficialFFXConfigureBreakpoint(nullptr));
    EXPECT_FALSE(ce::ffx_api::ShouldArmProtectedOfficialFFXConfigureBreakpoint("amd_fidelityfx_vk.dll"));
    EXPECT_FALSE(
        ce::ffx_api::ShouldArmProtectedOfficialFFXConfigureBreakpoint("amd_fidelityfx_framegeneration_vk.dll"));
}

TEST(FFXApiParsingTest, ProxyAndLegacyFFXModulesCanStillUseInlineExportHooks) {
    EXPECT_FALSE(ce::ffx_api::IsOfficialAMDFFXRuntimeModuleName("ffx_frameinterpolation_x64.dll"));
    EXPECT_FALSE(ce::ffx_api::IsOfficialAMDFFXRuntimeModuleName("nvngx_dlssg.dll"));
    EXPECT_FALSE(ce::ffx_api::IsOfficialAMDFFXRuntimeModuleName("fsr3fg.dll"));

    EXPECT_TRUE(ce::ffx_api::ShouldInlineHookFFXExportsForModule("ffx_frameinterpolation_x64.dll"));
    EXPECT_TRUE(ce::ffx_api::ShouldInlineHookFFXExportsForModule("ffx_framegeneration.dll"));
    EXPECT_TRUE(ce::ffx_api::ShouldInlineHookFFXExportsForModule("nvngx_dlssg.dll"));
    EXPECT_TRUE(ce::ffx_api::ShouldInlineHookFFXExportsForModule("fsr3mod.dll"));
    EXPECT_TRUE(ce::ffx_api::ShouldPatchFFXImportsForModule("ffx_framegeneration.dll"));
    EXPECT_TRUE(ce::ffx_api::ShouldPatchFFXImportsForModule("nvngx_dlssg.dll"));
    EXPECT_TRUE(ce::ffx_api::ShouldPatchFFXImportsForModule("fsr3mod.dll"));
}

// GTA session 20260925_165708: every ffxCreateContext was missed after each amd_fidelityfx_dx12.dll reload, so
// all six destroys were "Non-FG" and the all-FG-contexts-destroyed teardown never ran. The first configure on an
// unknown context must identify it from the packet's effect: FG configures (0x20002) on the FG context,
// RegisterUiResource (0x30002) on the swapchain context.
TEST(FFXApiParsingTest, UnobservedContextIsAdoptedFromItsFirstConfigureEffect) {
    using ce::ffx_api::ClassifyUnobservedContextFromConfigure;

    const auto fgContext = ClassifyUnobservedContextFromConfigure(ce::ffx_api::kConfigureDescTypeFrameGeneration, false);
    EXPECT_TRUE(fgContext.adopt);
    EXPECT_EQ(fgContext.effectId, ce::ffx_api::kEffectIdFrameGeneration);
    EXPECT_FALSE(fgContext.vulkan);

    const auto swapchainContext = ClassifyUnobservedContextFromConfigure(
        ce::ffx_api::kConfigureDescTypeFrameGenerationSwapChainRegisterUiResourceDX12, false);
    EXPECT_TRUE(swapchainContext.adopt);
    EXPECT_EQ(swapchainContext.effectId, ce::ffx_api::kEffectIdFrameGenerationSwapchain);
    EXPECT_FALSE(swapchainContext.vulkan);

    // The DX12 swapchain effect names its backend; a Vulkan runtime module cannot turn it into Vulkan.
    EXPECT_FALSE(ClassifyUnobservedContextFromConfigure(
                     ce::ffx_api::kConfigureDescTypeFrameGenerationSwapChainRegisterUiResourceDX12, true)
                     .vulkan);

    // The generic FG effect takes its backend from the runtime that served the call.
    const auto vulkanFgContext =
        ClassifyUnobservedContextFromConfigure(ce::ffx_api::kConfigureDescTypeFrameGeneration, true);
    EXPECT_TRUE(vulkanFgContext.adopt);
    EXPECT_TRUE(vulkanFgContext.vulkan);

    const auto vulkanSwapchain = ClassifyUnobservedContextFromConfigure(
        ce::ffx_api::MakeEffectSubId(ce::ffx_api::kEffectIdFrameGenerationSwapchainVulkan, 0x02u), false);
    EXPECT_TRUE(vulkanSwapchain.adopt);
    EXPECT_TRUE(vulkanSwapchain.vulkan);
    EXPECT_EQ(vulkanSwapchain.effectId, ce::ffx_api::kEffectIdFrameGenerationSwapchainVulkan);
}

TEST(FFXApiParsingTest, UnobservedContextAdoptionIgnoresNonFrameGenerationConfigures) {
    using ce::ffx_api::ClassifyUnobservedContextFromConfigure;
    // Upscaler (effect 0x01) and effect-less global configures (debug/key-value) never name an FG context.
    EXPECT_FALSE(ClassifyUnobservedContextFromConfigure(ce::ffx_api::MakeEffectSubId(0x00010000u, 0x02u), false).adopt);
    EXPECT_FALSE(ClassifyUnobservedContextFromConfigure(0x00000004ull, false).adopt);
    EXPECT_FALSE(ClassifyUnobservedContextFromConfigure(0, true).adopt);
}

TEST(FFXApiParsingTest, VulkanRuntimeModuleNamesAreRecognizedByFileName) {
    EXPECT_TRUE(ce::ffx_api::IsVulkanFFXRuntimeModuleName("amd_fidelityfx_vk.dll"));
    EXPECT_TRUE(ce::ffx_api::IsVulkanFFXRuntimeModuleName("C:\\Games\\X\\AMD_FidelityFX_FrameGeneration_VK.dll"));
    EXPECT_FALSE(ce::ffx_api::IsVulkanFFXRuntimeModuleName("amd_fidelityfx_dx12.dll"));
    EXPECT_FALSE(ce::ffx_api::IsVulkanFFXRuntimeModuleName("D:\\vk_games\\amd_fidelityfx_dx12.dll"));
    EXPECT_FALSE(ce::ffx_api::IsVulkanFFXRuntimeModuleName(nullptr));

    EXPECT_TRUE(ce::ffx_api::IsDX12FFXRuntimeModuleName("amd_fidelityfx_dx12.dll"));
    EXPECT_TRUE(ce::ffx_api::IsDX12FFXRuntimeModuleName("C:\\Games\\X\\AMD_FidelityFX_FrameGeneration_DX12.dll"));
    EXPECT_FALSE(ce::ffx_api::IsDX12FFXRuntimeModuleName("amd_fidelityfx_framegeneration_vk.dll"));
    EXPECT_FALSE(ce::ffx_api::IsDX12FFXRuntimeModuleName("D:\\dx12_games\\amd_fidelityfx_vk.dll"));
    EXPECT_FALSE(ce::ffx_api::IsDX12FFXRuntimeModuleName(nullptr));
}

TEST(FFXApiParsingTest, DualBackendFFXModulesSkipMismatchedGraphicsApi) {
    using ce::ffx_api::ShouldSkipFFXModuleForActiveGraphicsApi;

    // Non-Vulkan process with both DX12 and VK FFX DLLs loaded: hook DX12, skip VK.
    EXPECT_FALSE(ShouldSkipFFXModuleForActiveGraphicsApi("amd_fidelityfx_framegeneration_dx12.dll", false, false));
    EXPECT_TRUE(ShouldSkipFFXModuleForActiveGraphicsApi("amd_fidelityfx_framegeneration_vk.dll", false, true));
    EXPECT_TRUE(ShouldSkipFFXModuleForActiveGraphicsApi("amd_fidelityfx_vk.dll", false, true));

    // Vulkan-only process before VulkanActive latches still allows hooking VK when no DX12 module was hooked.
    EXPECT_FALSE(ShouldSkipFFXModuleForActiveGraphicsApi("amd_fidelityfx_framegeneration_vk.dll", false, false));

    // Active Vulkan process skips DX12 FFX modules and allows VK FFX modules.
    EXPECT_TRUE(ShouldSkipFFXModuleForActiveGraphicsApi("amd_fidelityfx_framegeneration_dx12.dll", true, false));
    EXPECT_TRUE(ShouldSkipFFXModuleForActiveGraphicsApi("amd_fidelityfx_dx12.dll", true, false));
    EXPECT_FALSE(ShouldSkipFFXModuleForActiveGraphicsApi("amd_fidelityfx_framegeneration_vk.dll", true, false));
}

// FSR -> DLSS switch: a configure of the departing FSR context can still arrive after DLSS FG turned on. DLSS FG has
// cleared the FSR state by then, which must not read as a loss to repair.
TEST(FFXApiParsingTest, ARepeatedEnableRestoresLostFSRButNeverTakesOverFromDLSS) {
    using ce::ffx_api::ShouldRestoreFSRFGFromRepeatedEnable;
    FGCompatibility fg;
    const auto restores = [&fg] {
        return ShouldRestoreFSRFGFromRepeatedEnable(fg.IsFSRFGApiActive(), fg.HasDirectFFXApiConfirmation(),
                                                    fg.IsDLSSFGApiActive());
    };
    fg.SetFSRFGActive(true);
    fg.MarkDirectFFXApiConfirmation();
    EXPECT_FALSE(restores()) << "nothing is lost";

    fg.SetDLSSFGActive(true, 4);
    ASSERT_FALSE(fg.IsFSRFGApiActive());
    EXPECT_FALSE(restores()) << "DLSS FG owns presentation now";

    fg.SetDLSSFGActive(false);
    EXPECT_TRUE(restores()) << "back to an FSR context that was never disabled";
    fg.SetFSRFGActive(true);
    EXPECT_TRUE(restores()) << "the confirmation is still missing";
    fg.MarkDirectFFXApiConfirmation();
    EXPECT_FALSE(restores());
}

// Alan Wake 2 + OptiScaler (`FG Input=DLSSG via Streamline`, `FG Output=DLSSG (FFX + Enabler)`, 2x/4x FG):
// `sl.dlss_g.dll` stays the sole DXGI presenter while `amd_fidelityfx_framegeneration_dx12.dll` is called purely
// as a compute interpolator (no FFX swapchain context, `swapChain=null`, `presentCallback=null`).
TEST(FFXApiParsingTest, StreamlineHostedComputeOnlyFFXDoesNotHijackActiveDLSSG) {
    using ce::ffx_api::ShouldBypassNativeFSRTeardownForDestroyedContext;
    using ce::ffx_api::ShouldTreatFFXConfigureAsStreamlineHostedAuxiliaryCompute;

    // Pure compute-only FFX configure under live Streamline FG: treated as auxiliary.
    EXPECT_TRUE(ShouldTreatFFXConfigureAsStreamlineHostedAuxiliaryCompute(
        /*recognizedFGConfigure=*/true, /*hasConfigSwapChain=*/false, /*hasAppPresentCallback=*/false,
        /*hasCallbackBridge=*/false, /*hasLiveFFXSwapchainContext=*/false,
        /*runtimeOwnedSwapchainActive=*/false, /*streamlineFGRunning=*/true));

    // Any real FFX presentation ownership evidence (swapChain, present callback, bridge, FFX swapchain context,
    // runtime-owned swapchain, or Streamline FG inactive) keeps native FSR FG routing active.
    EXPECT_FALSE(ShouldTreatFFXConfigureAsStreamlineHostedAuxiliaryCompute(true, true, false, false, false, false, true));
    EXPECT_FALSE(ShouldTreatFFXConfigureAsStreamlineHostedAuxiliaryCompute(true, false, true, false, false, false, true));
    EXPECT_FALSE(ShouldTreatFFXConfigureAsStreamlineHostedAuxiliaryCompute(true, false, false, true, false, false, true));
    EXPECT_FALSE(ShouldTreatFFXConfigureAsStreamlineHostedAuxiliaryCompute(true, false, false, false, true, false, true));
    EXPECT_FALSE(ShouldTreatFFXConfigureAsStreamlineHostedAuxiliaryCompute(true, false, false, false, false, true, true));
    EXPECT_FALSE(ShouldTreatFFXConfigureAsStreamlineHostedAuxiliaryCompute(true, false, false, false, false, false, false));
    EXPECT_FALSE(ShouldTreatFFXConfigureAsStreamlineHostedAuxiliaryCompute(false, false, false, false, false, false, true));

    // Destroying an auxiliary compute-only context skips native FSR teardown both while Streamline FG is on and
    // seconds later after returning to the menu (Streamline FG off).
    EXPECT_TRUE(ShouldBypassNativeFSRTeardownForDestroyedContext(
        /*isFGSwapchainContext=*/false, /*isStreamlineAuxiliaryContext=*/true, /*wasConfiguredForNativeFSR=*/false,
        /*hasLiveFFXSwapchainContext=*/false, /*runtimeOwnedSwapchainActive=*/false, /*streamlineFGRunning=*/true));
    EXPECT_TRUE(ShouldBypassNativeFSRTeardownForDestroyedContext(false, true, false, false, false, false));

    // Unconfigured effect context created/destroyed while Streamline FG is active (no FFX swapchain) also bypasses.
    EXPECT_TRUE(ShouldBypassNativeFSRTeardownForDestroyedContext(false, false, false, false, false, true));

    // Real native FSR contexts (swapchain context, or native-configured effect context, or non-auxiliary destroy
    // after native FSR) still run full native FSR teardown.
    EXPECT_FALSE(ShouldBypassNativeFSRTeardownForDestroyedContext(true, true, false, false, false, true));
    EXPECT_FALSE(ShouldBypassNativeFSRTeardownForDestroyedContext(false, false, true, false, false, true));
    EXPECT_FALSE(ShouldBypassNativeFSRTeardownForDestroyedContext(false, false, false, true, false, true));
    EXPECT_FALSE(ShouldBypassNativeFSRTeardownForDestroyedContext(false, false, false, false, true, true));
    EXPECT_FALSE(ShouldBypassNativeFSRTeardownForDestroyedContext(false, false, false, false, false, false));
}

TEST(FFXHookValidationTest, ProbeRecognizesExpectedInlineDetourSnapshot) {
#ifdef _WIN64
    std::array<unsigned char, 14> snapshot{};
#else
    std::array<unsigned char, 5> snapshot{};
#endif
    FillInlineDetourSnapshot(snapshot, snapshot.data(), reinterpret_cast<void*>(&DummyFFXDetour));

    const auto probeResult =
        FFXHook::detail::ProbeExpectedInlineDetourInstalled(snapshot.data(), reinterpret_cast<void*>(&DummyFFXDetour));
    EXPECT_EQ(probeResult.state, FFXHook::detail::InlineDetourProbeState::kInstalledExpected);
    EXPECT_EQ(probeResult.win32Error, ERROR_SUCCESS);
}

TEST(FFXHookValidationTest, SnapshotRejectsChangedDetourTarget) {
#ifdef _WIN64
    std::array<unsigned char, 14> snapshot{};
#else
    std::array<unsigned char, 5> snapshot{};
#endif
    FillInlineDetourSnapshot(snapshot, snapshot.data(), reinterpret_cast<void*>(&DummyFFXDetour));

    EXPECT_FALSE(FFXHook::detail::SnapshotMatchesExpectedInlineDetour(snapshot.data(), snapshot.data(), snapshot.size(),
                                                                      reinterpret_cast<void*>(&OtherDummyFFXDetour)));
}

TEST(FFXHookValidationTest, ProbeHandlesUnreadableTargetGracefully) {
    const auto probeResult = FFXHook::detail::ProbeExpectedInlineDetourInstalled(
        reinterpret_cast<void*>(static_cast<uintptr_t>(1)), reinterpret_cast<void*>(&DummyFFXDetour));
    EXPECT_EQ(probeResult.state, FFXHook::detail::InlineDetourProbeState::kUnreadableTarget);
    EXPECT_NE(probeResult.win32Error, ERROR_SUCCESS);
}

}  // namespace
