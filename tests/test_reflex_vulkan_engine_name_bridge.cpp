#include <gtest/gtest.h>

#include <cstring>
#include <filesystem>
#include <string>

#include "hook/vulkan_layer/vulkan_reflex_limiter.h"
#include "source_fragment_reader.h"

// The implementation fact ReflexLimiter gates on is read in the Vulkan layer
// (VkApplicationInfo::pEngineName at vkCreateInstance) and its only consumers live in the hook DLL:
// ArmNgxDrsOverridesIfConfigured -> EnsureNvApiQueryInterfaceInterception, gated by
// IsNvApiConsumerRoutingWanted() = ngx_drs::IsArmed() || flip_metering_bridge::IsTranslatedNvApiResident().
// `inline ReflexLimiter g_ReflexLimiter` exists once per module - tools/build/build_common.py keeps
// hook/vulkan_layer out of the hook DLL and tools/build/build_vulkan_layer.py links only a selected
// subset into the layer - so a fact the layer recorded in its own copy is one nothing reads, and in a
// process that presents on Vulkan no Direct3D device is ever handed to the hook DLL, whose Init()
// then defers until its budget runs out and never installs the requested interception.
//
// The hand-over is therefore two one-way edges without polling: the layer stores the name, exports it
// and pushes it into a resident hook DLL, and the hook pulls it through that export when it loads
// after the instance already exists. Neither edge can be driven from a unit test - two separate
// images, and the layer is not linked here at all - so these tests pin the wiring that makes each edge
// happen, plus the storage contract deciding whether the getter carries an answer or silence.

namespace {

using ce::test_source::ReadFile;

std::string ReadProjectSource(const char* relativePath) {
    return ReadFile(std::filesystem::current_path() / relativePath);
}

}  // namespace

// The export the hook DLL resolves by name. The layer links no .def file in any link command, so
// __declspec(dllexport) is the whole export mechanism: a declaration that loses the attribute still
// compiles and still links, and every GetProcAddress for it returns null, which fails closed in
// silence and leaves the hook's fact unknown for the whole process.
TEST(ReflexVulkanEngineNameBridge, TheLayerExportsTheNameItStored) {
    const std::string bridgeHeader = ReadProjectSource("hook/vulkan_layer/layer_wsi_surface_bridge.h");
    const std::string bridge = ReadProjectSource("hook/vulkan_layer/layer_wsi_surface_bridge.cpp");
    ASSERT_FALSE(bridgeHeader.empty());
    ASSERT_FALSE(bridge.empty());

    const std::string declaration =
        "extern \"C\" __declspec(dllexport) BOOL CEVulkanLayerApplicationEngineName("
        "char* buffer, uint32_t capacity)";
    EXPECT_NE(bridgeHeader.find(declaration), std::string::npos)
        << "the hook DLL resolves this export by name; it must stay dllexport";
    EXPECT_NE(bridge.find(declaration), std::string::npos) << "and it must be defined in the layer";
    EXPECT_NE(bridge.find("ce::vulkan_layer_engine_name::ReadApplicationEngineName(buffer, capacity)"),
              std::string::npos)
        << "the export has to answer from the name vkCreateInstance stored";
}

// The usual order: the hook is in the process before the game creates its instance, so the name is
// pushed into it at that moment instead of waiting for a pull nobody triggers. Stored before pushed,
// so a hook that arrives between the two still finds the name through the export.
TEST(ReflexVulkanEngineNameBridge, TheLayerStoresAndPushesTheNameItReads) {
    const std::string layer = ReadProjectSource("hook/vulkan_layer/vulkan_reflex_limiter.h");
    ASSERT_FALSE(layer.empty());

    const size_t recorded = layer.find("g_ReflexLimiter.NoteVulkanInstanceEngineName(engineName)");
    const size_t stored = layer.find("StoreApplicationEngineName(engineName)");
    const size_t pushed = layer.find("PushApplicationEngineNameToHookDll(engineName)");
    ASSERT_NE(recorded, std::string::npos);
    ASSERT_NE(stored, std::string::npos) << "the name has to be kept for the hook DLL's pull";
    ASSERT_NE(pushed, std::string::npos) << "a hook that is already resident is told directly";
    EXPECT_LT(recorded, stored);
    EXPECT_LT(stored, pushed);

    EXPECT_NE(layer.find("GetModuleHandleW(L\"capture_hook_x64.dll\")"), std::string::npos);
    EXPECT_NE(layer.find("GetModuleHandleW(L\"capture_hook_x86.dll\")"), std::string::npos);
    EXPECT_NE(layer.find("GetProcAddress(hook, \"CEHookNoteVulkanApplicationEngineName\")"), std::string::npos)
        << "the push resolves the hook DLL's sink by name; the bare token also appears in a comment and in "
           "two log lines, so only the resolution itself proves the wiring";
    // Only the forbidding direction may be pushed: at vkCreateInstance a replacement d3d11.dll may
    // still be missing, so a native name has to be pulled later, when the hook DLL can tell.
    EXPECT_NE(layer.find("if (ce::reflex_translation_wrapper::IsD3DToVulkanTranslationEngine(engineName)) {\n"
                         "            ce::vulkan_layer_engine_name::PushApplicationEngineNameToHookDll(engineName)"),
              std::string::npos)
        << "the push sits inside the translation-name guard, or a native name escapes early";
    EXPECT_EQ(layer.find("LoadLibrary"), std::string::npos)
        << "the hook DLL is either resident or the name waits for its pull; nothing loads it";
}

// The guard the permitting answer now depends on. In this process d3d11.dll is the system's, so it
// must answer "no replacement" - a guard that refused here would take native pacing away from every
// native title - while a path it cannot read counts as a replacement, because that answer only ever
// withholds a permission.
TEST(ReflexVulkanEngineNameBridge, TheReplacementD3d11GuardOnlyRefusesWhatItCanSee) {
    EXPECT_FALSE(ce::reflex_translation_wrapper::MapsReplacementD3D11Implementation())
        << "the unit-test process loads the system's d3d11.dll, so no answer may be withheld";
}

// The other order: the instance already existed when the hook arrived. Init() runs from the
// nvapi64.dll load notification, which is the first moment this DLL can ask, so it asks before it
// defers - deferring is what left the requested interception uninstalled.
TEST(ReflexVulkanEngineNameBridge, TheHookExportsTheSinkAndPullsTheNameBeforeItDefers) {
    const std::string bootstrap = ReadProjectSource("hook/runtime/main_renderer_bootstrap.cpp");
    const std::string init = ReadProjectSource("hook/pacing/reflex_limiter_detail/nvapi_hooks.h");
    const std::string pull =
        ReadProjectSource("hook/pacing/reflex_limiter_detail/vulkan_layer_engine_name.h");
    const std::string limiterHeader = ReadProjectSource("hook/pacing/reflex_limiter_detail/interception.h");
    ASSERT_FALSE(bootstrap.empty());
    ASSERT_FALSE(init.empty());
    ASSERT_FALSE(pull.empty());
    ASSERT_FALSE(limiterHeader.empty());

    EXPECT_NE(bootstrap.find("extern \"C\" __declspec(dllexport) void "
                             "CEHookNoteVulkanApplicationEngineName(const char* engineName)"),
              std::string::npos)
        << "the layer resolves this export by name; it must stay dllexport and named as the layer calls it";
    EXPECT_NE(bootstrap.find("g_ReflexLimiter.NoteVulkanInstanceEngineName(engineName)"), std::string::npos)
        << "the sink feeds the fact the gate reads";

    const size_t query = init.find("QueryApplicationEngineName(");
    const size_t defer = init.find("reflexResolutionDeferred_.store(true");
    ASSERT_NE(query, std::string::npos) << "Init() has to ask the layer for the name";
    ASSERT_NE(defer, std::string::npos);
    EXPECT_LT(query, defer) << "asked before the deferral, or a Vulkan-native process never answers";
    EXPECT_NE(init.find("NoteVulkanInstanceEngineName(engineName)"), std::string::npos)
        << "an answered name goes through the same sink the layer's push uses";

    // The second moment that can ask. Init() runs once in a process that presents on Vulkan - when
    // nvapi64.dll loads - so an instance created after that leaves it unanswered; the request that
    // arrives later has to consult the name again before it gives up for the session.
    const size_t request =
        limiterHeader.find("inline void ReflexLimiter::EnsureNvApiQueryInterfaceInterception()");
    ASSERT_NE(request, std::string::npos);
    const std::string requestBody = limiterHeader.substr(request);
    const size_t askedAgain = requestBody.find("TryResolveImplementationFromVulkanLayer();");
    const size_t installed = requestBody.find("InstallQueryInterfaceInterceptionIfWanted();");
    ASSERT_NE(askedAgain, std::string::npos)
        << "the interception request has to ask the layer too, or a name that arrived after Init() never serves it";
    ASSERT_NE(installed, std::string::npos);
    EXPECT_LT(askedAgain, installed) << "the answer has to exist before the install is attempted";

    // The layer is the provider of that export: resolving it there would be asking itself.
    EXPECT_NE(pull.find("#if !defined(VK_LAYER_CE_OVERLAY)"), std::string::npos)
        << "the reader must be compiled out of the layer";
    EXPECT_NE(pull.find("CEVulkanLayerApplicationEngineName"), std::string::npos);
    EXPECT_NE(pull.find("GetModuleHandleW(L\"VK_LAYER_CE_overlay_x86.dll\")"), std::string::npos);
    EXPECT_NE(pull.find("GetModuleHandleW(L\"VK_LAYER_CE_overlay.dll\")"), std::string::npos);
    EXPECT_EQ(pull.find("LoadLibrary"), std::string::npos) << "resolved, never loaded";
}

// What the getter does with the name, which decides whether the hand-over carries an answer at all:
// an absent, empty or over-long name is not one, a stored name is answered whole, and a caller whose
// buffer cannot hold all of it gets nothing instead of a prefix. The prefix matters: ReflexLimiter
// compares the whole name, so a truncated "vkd3d" would be read as a native engine and the gate would
// install the very interception a translation layer forbids.
TEST(ReflexVulkanEngineNameBridge, TheStoredNameIsAnsweredWholeOrNotAtAll) {
    using ce::vulkan_layer_engine_name::kMaxApplicationEngineNameBytes;

    ce::vulkan_layer_engine_name::TestResetApplicationEngineNameForUnitTest();
    EXPECT_FALSE(ce::vulkan_layer_engine_name::StoreApplicationEngineName(nullptr));
    EXPECT_FALSE(ce::vulkan_layer_engine_name::StoreApplicationEngineName(""));

    char overlong[kMaxApplicationEngineNameBytes + 8] = {};
    memset(overlong, 'a', sizeof(overlong) - 1);
    EXPECT_FALSE(ce::vulkan_layer_engine_name::StoreApplicationEngineName(overlong));

    ASSERT_TRUE(ce::vulkan_layer_engine_name::StoreApplicationEngineName("vkd3d"));
    char buffer[kMaxApplicationEngineNameBytes] = {};
    EXPECT_FALSE(ce::vulkan_layer_engine_name::ReadApplicationEngineName(buffer, 5))
        << "five bytes cannot hold \"vkd3d\" and its terminator";
    EXPECT_STREQ(buffer, "") << "a refused read leaves no half-name behind";
    ASSERT_EQ(ce::vulkan_layer_engine_name::ReadApplicationEngineName(buffer, 6), TRUE);
    EXPECT_STREQ(buffer, "vkd3d");
    constexpr uint32_t kBufferBytes = static_cast<uint32_t>(sizeof(buffer));
    EXPECT_EQ(ce::vulkan_layer_engine_name::ReadApplicationEngineName(nullptr, kBufferBytes), FALSE);
    EXPECT_EQ(ce::vulkan_layer_engine_name::ReadApplicationEngineName(buffer, 0), FALSE);
}

// Two instances cannot be ordered, so the latest name answers - except in the direction that forbids
// work. A process that created DXVK's instance first must not let a later, differently named instance
// hand the hook DLL a native name: the pull would latch it, install the nvapi_QueryInterface patch and
// no later "DXVK" could take that back.
TEST(ReflexVulkanEngineNameBridge, ATranslationNameSurvivesALaterInstanceOfAnotherName) {
    using ce::vulkan_layer_engine_name::kMaxApplicationEngineNameBytes;

    ce::vulkan_layer_engine_name::TestResetApplicationEngineNameForUnitTest();
    ASSERT_TRUE(ce::vulkan_layer_engine_name::StoreApplicationEngineName("DXVK"));
    char buffer[kMaxApplicationEngineNameBytes] = {};
    constexpr uint32_t kBufferBytes = static_cast<uint32_t>(sizeof(buffer));
    ASSERT_EQ(ce::vulkan_layer_engine_name::ReadApplicationEngineName(buffer, kBufferBytes), TRUE);
    ASSERT_STREQ(buffer, "DXVK");

    EXPECT_FALSE(ce::vulkan_layer_engine_name::StoreApplicationEngineName("MyNativeVulkanGame"))
        << "the forbidding answer is kept once it is known";
    ASSERT_EQ(ce::vulkan_layer_engine_name::ReadApplicationEngineName(buffer, kBufferBytes), TRUE);
    EXPECT_STREQ(buffer, "DXVK");
}
