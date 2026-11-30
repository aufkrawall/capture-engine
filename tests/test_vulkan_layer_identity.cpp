#include <gtest/gtest.h>
#include "common/graphics/vulkan_layer_identity.h"

// Ownership of an implicit-layer entry decides what an uninstall may delete, so these cases pin the
// two ways it can go wrong: missing one of our own manifests (a stale registration survives an
// uninstall and keeps loading into every Vulkan title), or claiming a foreign one (another overlay
// loses its layer because Capture Engine was uninstalled). The uninstaller prunes by this predicate
// and by nothing else.

namespace {

using ce::vulkan_layer_identity::IsOwnedManifestPath;
using ce::vulkan_layer_identity::IsStagingDirectoryName;

constexpr const wchar_t* kOurManifest64 = L"VK_LAYER_CE_overlay.json";
constexpr const wchar_t* kOurManifest32 = L"VK_LAYER_CE_overlay_x86.json";
constexpr const wchar_t* kLegacyManifest = L"VK_LAYER_CAPTURE_overlay.json";

}  // namespace

TEST(VulkanLayerIdentityTest, RecognisesEveryManifestThisProductRegistered) {
    EXPECT_TRUE(IsOwnedManifestPath(kOurManifest64));
    EXPECT_TRUE(IsOwnedManifestPath(kOurManifest32)) << "the 32-bit layer must not survive an uninstall";
    EXPECT_TRUE(IsOwnedManifestPath(kLegacyManifest)) << "an upgrade must not leave the pre-rename name behind";

    // A registration value is the manifest's full path, which is how the loader stores it.
    EXPECT_TRUE(IsOwnedManifestPath(
        LR"(C:\Users\TestUser\AppData\Local\CaptureEngine\vulkan_layers\b7546\VK_LAYER_CE_overlay.json)"));
    EXPECT_TRUE(IsOwnedManifestPath(
        LR"(C:\ProgramData\CaptureEngine\vulkan_layers\b7162\VK_LAYER_CE_overlay_x86.json)"));

    EXPECT_TRUE(IsOwnedManifestPath(L"vK_lAyEr_cE_oVeRlAy.JsOn")) << "Windows paths compare without case";
    EXPECT_TRUE(IsOwnedManifestPath(LR"(\\server\share\VK_LAYER_CE_overlay.json)"));
    EXPECT_TRUE(IsOwnedManifestPath(LR"(C:/Games/VK_LAYER_CE_overlay.json)"));
}

TEST(VulkanLayerIdentityTest, NeverClaimsAnotherOverlaysLayer) {
    // Each of these is a real implicit-layer manifest name seen on machines that also run Capture
    // Engine. Pruning one would disable that overlay's Vulkan path after a Capture Engine uninstall.
    EXPECT_FALSE(IsOwnedManifestPath(LR"(C:\Program Files (x86)\Steam\steamoverlayvulkanlayer64.json)"));
    EXPECT_FALSE(IsOwnedManifestPath(LR"(C:\ProgramData\obs-studio-hook\graphics-hook64.json)"));
    EXPECT_FALSE(IsOwnedManifestPath(LR"(C:\Program Files (x86)\RivaTuner Statistics Server\rtssvklayer64.json)"));
    EXPECT_FALSE(IsOwnedManifestPath(LR"(C:\Program Files\NVIDIA Corporation\Vulkan\nvoglv64.json)"));
    EXPECT_FALSE(IsOwnedManifestPath(LR"(C:\Program Files\AMD\amdvlk64.json)"));
    EXPECT_FALSE(IsOwnedManifestPath(LR"(C:\ProgramData\Epic\EOS\eosvklayer64.json)"));
    EXPECT_FALSE(IsOwnedManifestPath(LR"(C:\ProgramData\Discord\discord_voice_vulkan.json)"));
    EXPECT_FALSE(IsOwnedManifestPath(LR"(C:\ProgramData\vulkandriverlayer\vk_layer_driver.json)"));
}

TEST(VulkanLayerIdentityTest, OwnershipIsAboutTheFileNameNotThePathAroundIt) {
    // Our name in a directory, or our directory with someone else's name, is not ours.
    EXPECT_TRUE(IsOwnedManifestPath(LR"(C:\Anything\At\All\VK_LAYER_CE_overlay.json)"));
    EXPECT_FALSE(IsOwnedManifestPath(LR"(C:\CaptureEngine\VK_LAYER_CE_overlay.dll)"));
    EXPECT_FALSE(IsOwnedManifestPath(LR"(C:\CaptureEngine\VK_LAYER_CE_overlay.json.bak)"))
        << "a backup of our manifest is not a registration the loader reads";
    EXPECT_FALSE(IsOwnedManifestPath(LR"(C:\CaptureEngine\VK_LAYER_CE_overlay.json.disabled)"));
    EXPECT_FALSE(IsOwnedManifestPath(LR"(C:\CaptureEngine\my_VK_LAYER_CE_overlay.json)"));
    EXPECT_FALSE(IsOwnedManifestPath(L""));
}

TEST(VulkanLayerIdentityTest, StagingDirectoriesAreBuildFoldersOnly) {
    EXPECT_TRUE(IsStagingDirectoryName(L"b7162"));
    EXPECT_TRUE(IsStagingDirectoryName(L"b7546"));
    EXPECT_TRUE(IsStagingDirectoryName(L"B7162")) << "directory names compare without case";
    EXPECT_TRUE(IsStagingDirectoryName(L"b1"));

    EXPECT_FALSE(IsStagingDirectoryName(L"b")) << "the prefix alone names nothing";
    EXPECT_FALSE(IsStagingDirectoryName(L"backup"));
    EXPECT_FALSE(IsStagingDirectoryName(L"b71a"));
    EXPECT_FALSE(IsStagingDirectoryName(L"b_7162"));
    EXPECT_FALSE(IsStagingDirectoryName(L"7162"));
    EXPECT_FALSE(IsStagingDirectoryName(L"vulkan_layers"));
    EXPECT_FALSE(IsStagingDirectoryName(L""));
}

// The names are the contract with the Vulkan loader and with what is already deployed on disk.
TEST(VulkanLayerIdentityTest, PublishedNamesArePinned) {
    EXPECT_STREQ(ce::vulkan_layer_identity::kImplicitLayersKey, L"SOFTWARE\\Khronos\\Vulkan\\ImplicitLayers");
    EXPECT_STREQ(ce::vulkan_layer_identity::kStagingSubdirectory, L"CaptureEngine\\vulkan_layers");
    EXPECT_STREQ(ce::vulkan_layer_identity::kManifest64FileName, L"VK_LAYER_CE_overlay.json");
    EXPECT_STREQ(ce::vulkan_layer_identity::kManifest32FileName, L"VK_LAYER_CE_overlay_x86.json");
    EXPECT_STREQ(ce::vulkan_layer_identity::kLegacyManifestFileName, L"VK_LAYER_CAPTURE_overlay.json");
}
