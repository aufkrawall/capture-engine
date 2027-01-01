#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

#include "hook/runtime/hook_diag_isolate.h"
#include "source_fragment_reader.h"

namespace diag = ce::hook_diag_isolate;

namespace {

struct ScopedTempDir {
    std::filesystem::path path;

    ScopedTempDir() {
        const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               ("ce_hook_diag_isolate_ut_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(tick));
        std::filesystem::create_directories(path);
    }

    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

struct ScopedEnvVar {
    std::string name;
    bool hadPrevious = false;
    std::string previous;

    explicit ScopedEnvVar(const char* varName, const char* value) : name(varName) {
        char buf[1024] = {};
        const DWORD len = GetEnvironmentVariableA(varName, buf, static_cast<DWORD>(sizeof(buf)));
        if (len > 0 && len < sizeof(buf)) {
            hadPrevious = true;
            previous.assign(buf, len);
        }
        SetEnvironmentVariableA(varName, value);
    }

    ~ScopedEnvVar() {
        SetEnvironmentVariableA(name.c_str(), hadPrevious ? previous.c_str() : nullptr);
    }
};

void WriteTextFile(const std::filesystem::path& path, const std::string& content) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::string ReadSource(const char* relativePath) {
    return ce::test_source::ReadLogicalSource(std::filesystem::current_path() / relativePath);
}

std::string Between(const std::string& source, const std::string& begin, const std::string& end) {
    const size_t beginPos = source.find(begin);
    if (beginPos == std::string::npos) {
        return {};
    }
    const size_t endPos = source.find(end, beginPos + begin.size());
    return source.substr(beginPos, endPos == std::string::npos ? std::string::npos : endPos - beginPos);
}

}  // namespace

TEST(HookDiagIsolateTest, EmptyAndCommentOnlySpecsYieldNone) {
    const diag::ParseResult empty = diag::ParseSpecification("", "Dead Space.exe");
    EXPECT_EQ(empty.mask, diag::kNone);
    EXPECT_EQ(empty.matchedLines, 0u);
    EXPECT_EQ(empty.unknownTokenCount, 0u);
    EXPECT_EQ(diag::FormatMask(empty.mask), "none");

    const diag::ParseResult comments = diag::ParseSpecification("# comment\r\n   # indented\n", "Dead Space.exe");
    EXPECT_EQ(comments.mask, diag::kNone);
    EXPECT_EQ(comments.matchedLines, 0u);
    EXPECT_EQ(comments.unknownTokenCount, 0u);
}

TEST(HookDiagIsolateTest, ParsesFlagsPresetsSeparatorsAndUtf8Bom) {
    const std::string withBom = "\xEF\xBB\xBFno_exe_iat, NO_FATAL_HOOKS; skip_ldr_hook | no_opengl_hooks # note\n";
    const diag::ParseResult parsed = diag::ParseSpecification(withBom, "Dead Space.exe");
    EXPECT_EQ(parsed.mask,
              diag::kSkipPrimaryExeIat | diag::kSkipFatalHooks | diag::kSkipLdrLoadDllHook | diag::kSkipOpenGLHooks);
    EXPECT_EQ(parsed.unknownTokenCount, 0u);
    EXPECT_EQ(diag::FormatMask(parsed.mask), "no_exe_iat,no_fatal_hooks,no_ldr_hook,no_opengl_hooks");

    EXPECT_EQ(diag::ParseSpecification("safe_probe", "game.exe").mask, diag::kPresetSafeProbe);
    EXPECT_EQ(diag::ParseSpecification("minimal_dx12", "game.exe").mask, diag::kPresetMinimalDx12);
    EXPECT_EQ(diag::ParseSpecification("all_hooks", "game.exe").mask, diag::kPresetAllHooks);
    EXPECT_EQ(diag::ParseSpecification("dormant", "game.exe").mask, diag::kForceDormant);
    EXPECT_EQ(diag::ParseSpecification("minimal_attach", "game.exe").mask, diag::kForceDormant);
}

TEST(HookDiagIsolateTest, ProcessScopedLinesMatchOnlyTargetExecutable) {
    const char* spec =
        "Dead Space.exe: safe_probe\n"
        "\"E:\\Games\\Other Game.exe\": dormant\n"
        "other.exe: no_crash_handler\n";

    const diag::ParseResult deadSpace = diag::ParseSpecification(spec, "dead space.exe");
    EXPECT_EQ(deadSpace.mask, diag::kPresetSafeProbe);
    EXPECT_EQ(deadSpace.matchedLines, 1u);

    const diag::ParseResult otherGame = diag::ParseSpecification(spec, "Other Game.exe");
    EXPECT_EQ(otherGame.mask, diag::kForceDormant);
    EXPECT_EQ(otherGame.matchedLines, 1u);

    const diag::ParseResult unrelated = diag::ParseSpecification(spec, "witcher3.exe");
    EXPECT_EQ(unrelated.mask, diag::kNone);
    EXPECT_EQ(unrelated.matchedLines, 0u);
}

TEST(HookDiagIsolateTest, ApostropheInAnUnquotedSelectorStaysScopedToThatProcess) {
    const char* spec = "Tom Clancy's Game.exe: dormant\n";

    const diag::ParseResult target = diag::ParseSpecification(spec, "tom clancy's game.exe");
    EXPECT_EQ(target.mask, diag::kForceDormant);
    EXPECT_EQ(target.matchedLines, 1u);
    EXPECT_EQ(target.malformedLineCount, 0u);

    const diag::ParseResult unrelated = diag::ParseSpecification(spec, "witcher3.exe");
    EXPECT_EQ(unrelated.mask, diag::kNone);
    EXPECT_EQ(unrelated.matchedLines, 0u);
    EXPECT_EQ(unrelated.unknownTokenCount, 0u);
    EXPECT_EQ(unrelated.malformedLineCount, 0u);
}

TEST(HookDiagIsolateTest, MalformedQuotedSelectorsAreRejectedInsteadOfBecomingGlobalFlags) {
    const char* malformedSpecs[] = {
        "\"Tom Clancy's Game.exe: dormant\n",
        "\"Tom Clancy's Game.exe\" trailing: dormant\n",
        "'Tom Clancy's Game.exe': dormant\n",
        "Tom Clancy's Game.exe dormant\n",
    };
    for (const char* spec : malformedSpecs) {
        const diag::ParseResult parsed = diag::ParseSpecification(spec, "witcher3.exe");
        EXPECT_EQ(parsed.mask, diag::kNone) << spec;
        EXPECT_EQ(parsed.matchedLines, 0u) << spec;
        EXPECT_EQ(parsed.unknownTokenCount, 0u) << spec;
        EXPECT_EQ(parsed.malformedLineCount, 1u) << spec;
    }

    const diag::ParseResult quoted = diag::ParseSpecification("\"Tom Clancy's Game.exe\": dormant\n",
                                                               "Tom Clancy's Game.exe");
    EXPECT_EQ(quoted.mask, diag::kForceDormant);
    EXPECT_EQ(quoted.matchedLines, 1u);
    EXPECT_EQ(quoted.malformedLineCount, 0u);
}

TEST(HookDiagIsolateTest, EmptyScopedSelectorsAreRejectedInsteadOfBecomingGlobalFlags) {
    const char* malformedSpecs[] = {
        ": dormant\n",
        "\"\": dormant\n",
        "'' : dormant\n",
        "\"   \": dormant\n",
    };
    for (const char* spec : malformedSpecs) {
        const diag::ParseResult parsed = diag::ParseSpecification(spec, "witcher3.exe");
        EXPECT_EQ(parsed.mask, diag::kNone) << spec;
        EXPECT_EQ(parsed.matchedLines, 0u) << spec;
        EXPECT_EQ(parsed.unknownTokenCount, 0u) << spec;
        EXPECT_EQ(parsed.malformedLineCount, 1u) << spec;
    }

    // The '*' wildcard remains the intentional match-every-process selector.
    const diag::ParseResult wildcard = diag::ParseSpecification("*: dormant\n", "witcher3.exe");
    EXPECT_EQ(wildcard.mask, diag::kForceDormant);
    EXPECT_EQ(wildcard.matchedLines, 1u);
    EXPECT_EQ(wildcard.malformedLineCount, 0u);

    // A rejected empty selector must not leak its flags onto an unrelated process.
    const diag::ParseResult mixed = diag::ParseSpecification(": dormant\nno_exe_iat\n", "witcher3.exe");
    EXPECT_EQ(mixed.mask, diag::kSkipPrimaryExeIat);
    EXPECT_EQ(mixed.matchedLines, 1u);
    EXPECT_EQ(mixed.malformedLineCount, 1u);
}

TEST(HookDiagIsolateTest, WildcardAndMultiLineSpecsCombineAndRecordUnknownTokens) {
    const char* spec =
        "*: no_exe_iat\n"
        "Dead Space.exe: no_fatal_hooks, bad_flag_xyz, no_ldr_hook\n";

    const diag::ParseResult parsed = diag::ParseSpecification(spec, "Dead Space.exe");
    EXPECT_EQ(parsed.mask, diag::kSkipPrimaryExeIat | diag::kSkipFatalHooks | diag::kSkipLdrLoadDllHook);
    EXPECT_EQ(parsed.matchedLines, 2u);
    EXPECT_EQ(parsed.unknownTokenCount, 1u);
    EXPECT_STREQ(parsed.firstUnknownToken, "bad_flag_xyz");
}

TEST(HookDiagIsolateTest, SlInitMonitorRetryUsesTheGuardedInstallationEntryPoint) {
    const std::string route = ReadSource("hook/streamline/streamline_ota_preferences.cpp");
    const std::string install = Between(route, "void InstallSlInitRouteIfConfigured()", "bool WasSlInitObserved()");
    ASSERT_FALSE(install.empty());
    const size_t guard = install.find("if (ce::hook_diag_isolate::SkipStreamlineNgxHooks())");
    const size_t patch = install.find("IATHook::PatchIATAllModules");
    ASSERT_NE(guard, std::string::npos);
    ASSERT_NE(patch, std::string::npos);
    EXPECT_LT(guard, patch) << "the monitor can retry this function without rechecking the mask";

    const std::string hookThread = ReadSource("hook/runtime/main_hookthread.cpp");
    const size_t service = hookThread.find("ce::module_replacement::ServicePendingRebinds();");
    ASSERT_NE(service, std::string::npos);
    EXPECT_NE(hookThread.find("ce::streamline_ota::InstallSlInitRouteIfConfigured()", service), std::string::npos)
        << "the periodic retry must remain covered by the entry-point guard";
}

TEST(HookDiagIsolateTest, FfxDelayedLoadAndRenderRetryUseGuardedInstallationEntryPoints) {
    const std::string api = ReadSource("hook/ffx/ffx_hook_api.cpp");
    const std::string registerHooks = Between(api, "void RegisterDynamicHooks()", "bool InstallBridgeOnTrackedContexts");
    const std::string init = Between(api, "void Init()", "bool IsInitialized()");
    ASSERT_FALSE(registerHooks.empty());
    ASSERT_FALSE(init.empty());
    const size_t registerGuard = registerHooks.find("if (ce::hook_diag_isolate::SkipStreamlineNgxHooks())");
    const size_t initGuard = init.find("if (ce::hook_diag_isolate::SkipStreamlineNgxHooks())");
    ASSERT_NE(registerGuard, std::string::npos);
    ASSERT_NE(initGuard, std::string::npos);
    const size_t registerCall = registerHooks.find("ffx_hook_RegisterDynamicHooksOnce()");
    const size_t installCall = init.find("ffx_hook_InstallHooksForModule");
    ASSERT_NE(registerCall, std::string::npos);
    ASSERT_NE(installCall, std::string::npos);
    EXPECT_LT(registerGuard, registerCall);
    EXPECT_LT(initGuard, installCall);

    const std::string delayedLoad = ReadSource("hook/runtime/main_overlay_detect.cpp");
    const size_t delayedGuard = delayedLoad.find("if (!ce::hook_diag_isolate::SkipStreamlineNgxHooks() &&");
    ASSERT_NE(delayedGuard, std::string::npos);
    EXPECT_NE(delayedLoad.find("FFXHook::Init()", delayedGuard), std::string::npos)
        << "the delayed-module route and the entry point must both enforce isolation";

    const std::string renderLoop = ReadSource("hook/d3d12/dx12_hook_process.cpp");
    const size_t retry = renderLoop.find("if (++s_ffxRetryCounter % 60 == 0)");
    ASSERT_NE(retry, std::string::npos);
    EXPECT_NE(renderLoop.find("FFXHook::Init()", retry), std::string::npos)
        << "the 60-frame retry must remain covered by the entry-point guard";
}

TEST(HookDiagIsolateTest, InitializePrefersEnvThenSessionThenLogsThenInstallDir) {
    ScopedTempDir root;
    const std::filesystem::path installDir = root.path / "install";
    const std::filesystem::path logsDir = root.path / "logs";
    const std::filesystem::path sessionDir = logsDir / "20261230_200000";
    std::filesystem::create_directories(installDir);
    std::filesystem::create_directories(sessionDir);

    const std::string sessionAcp = sessionDir.string();

    {
        ScopedEnvVar clearEnv(diag::kEnvVarName, nullptr);
        diag::Initialize(installDir.c_str(), sessionAcp.c_str(), "Dead Space.exe");
        EXPECT_FALSE(diag::IsActive());
        EXPECT_EQ(diag::Mask(), diag::kNone);

        WriteTextFile(installDir / "hook_diag_isolate.txt", "Dead Space.exe: safe_probe\n");
        diag::Initialize(installDir.c_str(), sessionAcp.c_str(), "Dead Space.exe");
        EXPECT_TRUE(diag::SkipPrimaryExeIat());
        EXPECT_TRUE(diag::SkipFatalHooks());
        EXPECT_TRUE(diag::SkipLdrLoadDllHook());
        EXPECT_FALSE(diag::ForceDormant());
        EXPECT_STREQ(diag::State().source, "install/hook_diag_isolate.txt");

        // Unmatched process stays completely unaffected.
        diag::Initialize(installDir.c_str(), sessionAcp.c_str(), "witcher3.exe");
        EXPECT_FALSE(diag::IsActive());

        // Session marker overrides install marker.
        WriteTextFile(sessionDir / "hook_diag_isolate.txt", "Dead Space.exe: dormant\n");
        diag::Initialize(installDir.c_str(), sessionAcp.c_str(), "Dead Space.exe");
        EXPECT_TRUE(diag::ForceDormant());
        EXPECT_FALSE(diag::SkipPrimaryExeIat());
        EXPECT_STREQ(diag::State().source, "session/hook_diag_isolate.txt");
    }

    {
        // Env var overrides marker files.
        ScopedEnvVar env(diag::kEnvVarName, "Dead Space.exe: no_exe_iat");
        diag::Initialize(installDir.c_str(), sessionAcp.c_str(), "Dead Space.exe");
        EXPECT_EQ(diag::Mask(), diag::kSkipPrimaryExeIat);
        EXPECT_STREQ(diag::State().source, diag::kEnvVarName);
    }

    diag::SetMaskForTesting(diag::kNone);
}

TEST(HookDiagIsolateTest, InitializeRetainsMalformedLineDiagnosticsWithoutApplyingFlags) {
    ScopedEnvVar env(diag::kEnvVarName, "\"Tom Clancy's Game.exe: dormant\n");
    diag::Initialize(nullptr, nullptr, "witcher3.exe");
    EXPECT_EQ(diag::Mask(), diag::kNone);
    EXPECT_EQ(diag::State().malformedLineCount, 1u);
    EXPECT_EQ(diag::State().unknownTokenCount, 0u);
    diag::SetMaskForTesting(diag::kNone);
}
