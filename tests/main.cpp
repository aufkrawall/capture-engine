#include <gtest/gtest.h>
#include <windows.h>

#include <filesystem>
#include <optional>

#include "unit_test_log_reset.h"

std::optional<int> RunRuntimePackagePathProbe(int argc, char** argv);
std::optional<int> RunFatalExitChildProbe(int argc, char** argv);
std::optional<int> RunInjectControlChannelChildProbe(int argc, char** argv);
std::optional<int> RunWebUiFixtureServerProbe(int argc, char** argv);

int main(int argc, char** argv) {
    if (const auto probe = RunRuntimePackagePathProbe(argc, argv))
        return *probe;
    if (const auto fatalProbe = RunFatalExitChildProbe(argc, argv))
        return *fatalProbe;
    if (const auto controlProbe = RunInjectControlChannelChildProbe(argc, argv))
        return *controlProbe;
    if (const auto webuiFixture = RunWebUiFixtureServerProbe(argc, argv))
        return *webuiFixture;
    ::testing::InitGoogleTest(&argc, argv);
    wchar_t executable[MAX_PATH] = {};
    if (!GTEST_FLAG_GET(list_tests) && GetModuleFileNameW(nullptr, executable, MAX_PATH) != 0) {
        ce::test::ResetLogsOfEarlierTestRun(std::filesystem::path(executable).parent_path() / L"logs",
                                            L"CE_UNIT_TEST_LOGS_RESET");
    }
    return RUN_ALL_TESTS();
}
