#pragma once

#include <windows.h>

#include <gtest/gtest.h>

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>

namespace ce::test_support {

// The folder below the temporary one that belongs to the running test, the same on every call within that test. The
// test is in the name as a hash and never as its text: a name of 60 characters put the files below it past MAX_PATH as
// soon as the checkout was a few folders deeper, so tests failed on the release runner alone.
inline std::filesystem::path RunningTestFolder(const char* prefix) {
    const ::testing::TestInfo* const test = ::testing::UnitTest::GetInstance()->current_test_info();
    uint32_t hash = 2166136261u;  // FNV-1a
    if (test != nullptr) {
        for (const char character : std::string(test->test_suite_name()) + "." + test->name())
            hash = (hash ^ static_cast<unsigned char>(character)) * 16777619u;
    }
    char tag[9] = {};
    std::snprintf(tag, sizeof(tag), "%08x", hash);
    return std::filesystem::temp_directory_path() /
           (std::string(prefix) + "." + std::to_string(GetCurrentProcessId()) + "." + tag);
}

}  // namespace ce::test_support
