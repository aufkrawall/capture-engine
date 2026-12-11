#pragma once

// Shared includes and helpers for the test_config suite, which is split
// across several .cpp files to stay under the AGENTS.md size ceiling.

#include <gtest/gtest.h>
#include <windows.h>
#include "common/config/config.h"
#include "common/graphics/sharpen_policy.h"
#include "hook/ngx/nvngx_parameter_abi.h"

namespace {
[[maybe_unused]] std::string MakeTestPath(const char* filename) {
    // Include the process id so concurrently running unit-test binaries
    // (for example the product suite and the isolated sanitizer suite) never
    // clobber each other's config files.
    std::string uniqueName = std::string(filename) + "." + std::to_string(GetCurrentProcessId());
    char buffer[MAX_PATH] = {};
    DWORD length = GetFullPathNameA(uniqueName.c_str(), MAX_PATH, buffer, nullptr);
    if (length == 0 || length >= MAX_PATH) {
        return filename;
    }
    return buffer;
}

[[maybe_unused]] std::string DefaultTemplatePath() {
    char modulePath[MAX_PATH] = {};
    const DWORD length = GetModuleFileNameA(nullptr, modulePath, MAX_PATH);
    EXPECT_GT(length, 0u);
    EXPECT_LT(length, static_cast<DWORD>(MAX_PATH));
    std::string path(modulePath, length);
    const size_t testsSeparator = path.find_last_of("\\/");
    EXPECT_NE(testsSeparator, std::string::npos);
    if (testsSeparator == std::string::npos)
        return {};
    path.resize(testsSeparator);
    const size_t rootSeparator = path.find_last_of("\\/");
    EXPECT_NE(rootSeparator, std::string::npos);
    if (rootSeparator == std::string::npos)
        return {};
    path.resize(rootSeparator);
    return path + "\\captureengine\\config.ini.template";
}

// Two holders can block the next open, and neither answers to our sharing mode: a
// real-time scanner that has just seen the file (ERROR_SHARING_VIOLATION,
// ERROR_ACCESS_DENIED, ERROR_LOCK_VIOLATION), and a section object on the file - the
// scanner's scan, or the ANSI profile API's own cache, which the loader still reaches
// where no UTF-8 document could be built - which fails the open with
// ERROR_USER_MAPPED_FILE. Both end on their own, so wait them out instead of failing the
// case that happened to run then.
[[maybe_unused]] constexpr int kWriteOpenAttempts = 40;
[[maybe_unused]] constexpr DWORD kWriteOpenRetryDelayMs = 25;

// A failed write is reported here rather than asserted: a fatal assertion inside
// a helper only returns from the helper, so the test would go on and assert
// against whatever content the previous case left behind. That is how one
// transient open failure used to surface as two unrelated ConfigTest failures,
// naming a test whose own code was correct.
[[maybe_unused]] void WriteTextFile(const std::string& path, const std::string& content) {
    // Share read/write/delete rather than demanding exclusivity. These files are
    // written into the build tree, where a real-time scanner routinely holds a
    // transient handle on a file it has just seen created; an exclusive open
    // turns that into ERROR_SHARING_VIOLATION and fails whichever ConfigTest
    // happened to run at that moment. Two consecutive `--verify` runs on
    // 2026-08-31 failed on two different ConfigTest cases this way. Nothing here
    // needs exclusive access: the name already carries the process id.
    HANDLE file = INVALID_HANDLE_VALUE;
    DWORD openError = ERROR_SUCCESS;
    int attempts = 0;
    while (attempts < kWriteOpenAttempts) {
        ++attempts;
        file = CreateFileA(path.c_str(), GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            break;
        }
        openError = GetLastError();
        if (openError != ERROR_SHARING_VIOLATION && openError != ERROR_ACCESS_DENIED &&
            openError != ERROR_LOCK_VIOLATION && openError != ERROR_USER_MAPPED_FILE) {
            break;
        }
        Sleep(kWriteOpenRetryDelayMs);
    }
    if (file == INVALID_HANDLE_VALUE) {
        ADD_FAILURE() << "could not open " << path << " for writing after " << attempts << " attempts (Win32 error "
                      << openError << "); every later assertion in this test reads stale content";
        return;
    }
    DWORD written = 0;
    const BOOL wrote = WriteFile(file, content.data(), static_cast<DWORD>(content.size()), &written, nullptr);
    const DWORD writeError = wrote != FALSE ? ERROR_SUCCESS : GetLastError();
    CloseHandle(file);
    if (wrote == FALSE || written != static_cast<DWORD>(content.size())) {
        ADD_FAILURE() << "wrote " << written << " of " << content.size() << " bytes to " << path
                      << " (Win32 error " << writeError << "); every later assertion in this test reads stale content";
    }
}

[[maybe_unused]] std::string ReadTextFile(const std::string& path) {
    HANDLE file = CreateFileA(path.c_str(), GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    EXPECT_NE(file, INVALID_HANDLE_VALUE);
    if (file == INVALID_HANDLE_VALUE) {
        return {};
    }

    LARGE_INTEGER size = {};
    EXPECT_TRUE(GetFileSizeEx(file, &size));
    std::string content(static_cast<size_t>(size.QuadPart), '\0');
    DWORD read = 0;
    if (!content.empty()) {
        EXPECT_TRUE(ReadFile(file, content.data(), static_cast<DWORD>(content.size()), &read, nullptr));
        content.resize(read);
    }
    CloseHandle(file);
    return content;
}

[[maybe_unused]] void ExpectHotkey(const AppConfig::HotkeyConfig& hotkey, int vkey, const char* name) {
    EXPECT_EQ(hotkey.vkey, vkey) << name;
    EXPECT_TRUE(hotkey.ctrl) << name;
    EXPECT_FALSE(hotkey.shift || hotkey.alt || hotkey.win) << name;
}

// The settings a fresh install runs with: the active values of captureengine/config.ini.template. Every route to "no
// config.ini yet" must end here, whether the file could be created (a writable folder) or not (Program Files,
// unelevated): the bare AppConfig defaults bind no hotkey and name no output folder or frame rate.
[[maybe_unused]] void ExpectFreshInstallSettings(const AppConfig& config) {
    ExpectHotkey(config.hotkeyStartStop, '9', "start_stop");
    ExpectHotkey(config.hotkeyToggleOverlay, '8', "toggle_overlay");
    ExpectHotkey(config.hotkeyScreenshot, '0', "screenshot");
    ExpectHotkey(config.hotkeyAudioOnly, VK_OEM_MINUS, "audio_only");
    ExpectHotkey(config.hotkeyBenchmark, '7', "benchmark");
    ExpectHotkey(config.hotkeySaveReplay, '5', "save_replay");
    ExpectHotkey(config.hotkeyToggleReplay, '6', "toggle_replay");
    EXPECT_EQ(config.hotkeyStream.vkey, 0) << "nobody goes live by a key they did not choose";
    EXPECT_FALSE(config.streaming.enabled);
    EXPECT_EQ(config.video.outputDir, "%VIDEOS%\\Capture Engine");
    EXPECT_EQ(config.screenshotDir, "%VIDEOS%\\Capture Engine\\Screenshots");
    EXPECT_EQ(config.video.encoder, "auto");
    EXPECT_EQ(config.video.fps, 120);
    EXPECT_EQ(config.video.container, "mkv");
    EXPECT_EQ(config.captureMethod, "auto");
    EXPECT_EQ(config.logLevel, LogLevel::Trace);
    EXPECT_EQ(config.audioSources.size(), 1u);
    // [ReplayBuffer]: buffering is off until asked for, holds 30 s of RAM and trims rather than spilling to
    // disk. The bare defaults agree, so both routes to "no config.ini yet" end here.
    EXPECT_FALSE(config.replayBuffer.autoStart);
    EXPECT_EQ(config.replayBuffer.durationSeconds, ce::replay::kDefaultDurationSeconds);
    EXPECT_EQ(config.replayBuffer.storage, ce::replay::StorageMode::kRam);
    EXPECT_TRUE(config.replayBuffer.bufferDir.empty());
    EXPECT_TRUE(config.replayBuffer.outputDir.empty());
    EXPECT_TRUE(config.replayBuffer.maxMemoryAuto);
    EXPECT_EQ(config.replayBuffer.maxMemoryMb, 0u);
    EXPECT_TRUE(config.replayBuffer.maxDiskAuto);
    EXPECT_EQ(config.replayBuffer.maxDiskMb, 0u);
    EXPECT_FALSE(config.replayBuffer.clearAfterSave);
    EXPECT_TRUE(config.replayBuffer.resumeAfterRecording);
    // The media role reads the same values through [Video].replayBuffer.
    EXPECT_TRUE(config.video.replayBuffer == config.replayBuffer);
}
}  // namespace

class ConfigTest : public ::testing::Test {
protected:
    // Use absolute path because GetPrivateProfileString requires it or checks
    // C:\Windows
    std::string tempConfigFile;

    void SetUp() override {
        tempConfigFile = MakeTestPath("test_config.ini");

        // Clean up before test
        remove(tempConfigFile.c_str());
    }

    void TearDown() override {
        // Clean up after test
        remove(tempConfigFile.c_str());
    }

    void WriteConfig(const std::string& content) {
        WriteTextFile(tempConfigFile, content);
    }
};






















































class WhitelistEntryTest : public ::testing::Test {
protected:
    std::string tempConfigFile;

    void SetUp() override {
        tempConfigFile = MakeTestPath("test_whitelist_entry.ini");
        remove(tempConfigFile.c_str());
    }

    void TearDown() override {
        remove(tempConfigFile.c_str());
    }

    void WriteConfig(const std::string& content) {
        WriteTextFile(tempConfigFile, content);
    }
};
