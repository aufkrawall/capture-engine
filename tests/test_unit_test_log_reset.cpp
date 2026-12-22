#include "unit_test_log_reset.h"

#include <windows.h>

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string>

namespace {

namespace fs = std::filesystem;

class UnitTestLogResetTest : public ::testing::Test {
protected:
    void SetUp() override {
        const std::wstring unique = std::to_wstring(GetCurrentProcessId());
        root_ = fs::temp_directory_path() / (L"ce_unit_test_log_reset_" + unique);
        marker_ = L"CE_TEST_LOG_RESET_" + unique;
        fs::remove_all(root_);
        fs::create_directories(root_ / L"nested");
        SetEnvironmentVariableW(marker_.c_str(), nullptr);
    }

    void TearDown() override {
        SetEnvironmentVariableW(marker_.c_str(), nullptr);
        std::error_code error;
        fs::remove_all(root_, error);
    }

    static void Write(const fs::path& path) {
        std::ofstream(path) << "left by an earlier run";
    }

    fs::path root_;
    std::wstring marker_;
};

TEST_F(UnitTestLogResetTest, RemovesTheLogsOfAnEarlierRunAndNothingElse) {
    Write(root_ / L"hook_debug.log");
    Write(root_ / L"fps_limiter_trace.log");
    Write(root_ / L"session_manifest.txt");
    Write(root_ / L"nested" / L"scenario.log");

    EXPECT_EQ(ce::test::ResetLogsOfEarlierTestRun(root_, marker_.c_str()), 2u);

    EXPECT_FALSE(fs::exists(root_ / L"hook_debug.log"));
    EXPECT_FALSE(fs::exists(root_ / L"fps_limiter_trace.log"));
    EXPECT_TRUE(fs::exists(root_ / L"session_manifest.txt"));
    EXPECT_TRUE(fs::exists(root_ / L"nested" / L"scenario.log"));
}

TEST_F(UnitTestLogResetTest, AChildProcessOfTheRunKeepsItsParentsLogs) {
    ce::test::ResetLogsOfEarlierTestRun(root_, marker_.c_str());
    Write(root_ / L"hook_debug.log");

    // What a child sees: the marker it inherited.
    EXPECT_EQ(ce::test::ResetLogsOfEarlierTestRun(root_, marker_.c_str()), 0u);
    EXPECT_TRUE(fs::exists(root_ / L"hook_debug.log"));
}

TEST_F(UnitTestLogResetTest, AMissingDirectoryIsNotAnError) {
    EXPECT_EQ(ce::test::ResetLogsOfEarlierTestRun(root_ / L"absent", marker_.c_str()), 0u);
}

}  // namespace
