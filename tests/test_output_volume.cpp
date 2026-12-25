// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The output volume's free space (runtime/core/output_volume.h): the caller never waits for the query, and a query that
// hangs never holds the shutdown. The query is scripted, and every wait is on an event the script sets.
#include "runtime/core/output_volume.h"
#include "tests/hang_limit.h"

#include <gtest/gtest.h>

#include <windows.h>

#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {

using ce::engine::OutputVolume;
using ce::engine::ParentVolumeFolder;

constexpr DWORD kWaitMs = ce::test_support::kHangLimitMs;  // upper bound only

struct Event {
    explicit Event(bool manual = false) : handle(CreateEventW(nullptr, manual, FALSE, nullptr)) {}
    ~Event() { CloseHandle(handle); }
    Event(const Event&) = delete;
    Event& operator=(const Event&) = delete;
    bool Wait() const { return WaitForSingleObject(handle, kWaitMs) == WAIT_OBJECT_0; }
    void Set() const { SetEvent(handle); }
    HANDLE handle;
};

// A query that tells when it started, waits for leave to answer and names the folder it was asked for.
struct ScriptedVolume {
    Event started;
    Event release;
    std::mutex mutex;
    std::vector<std::string> asked;
    std::atomic<uint64_t> answer{0};

    OutputVolume::Query Query() {
        return [this](const std::string& directory, const std::atomic<bool>&) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                asked.push_back(directory);
            }
            started.Set();
            release.Wait();
            return answer.load();
        };
    }
    size_t Asked() {
        std::lock_guard<std::mutex> lock(mutex);
        return asked.size();
    }
};

// The worker stores an answer after its query returned; polling the reader is the only way to see it arrive, and the
// loop ends on the answer, not on a time.
uint64_t WaitForAnswer(OutputVolume& volume, const std::string& directory, bool live, uint64_t nowMs, uint64_t value) {
    const ULONGLONG until = GetTickCount64() + kWaitMs;
    uint64_t seen = volume.FreeBytes(directory, live, nowMs);
    while (seen != value && GetTickCount64() < until) {
        SwitchToThread();
        seen = volume.FreeBytes(directory, live, nowMs);
    }
    return seen;
}

TEST(OutputVolumeTest, TheCallerGetsTheLastAnswerAndNeverWaits) {
    ScriptedVolume script;
    OutputVolume volume(script.Query());
    EXPECT_EQ(volume.FreeBytes("a", false, 1000), 0u) << "not known yet";
    ASSERT_TRUE(script.started.Wait());
    EXPECT_EQ(volume.FreeBytes("a", false, 1000000), 0u) << "a query that hangs is neither waited for nor repeated";
    EXPECT_EQ(script.Asked(), 1u);
    script.answer = 500;
    script.release.Set();
    EXPECT_EQ(WaitForAnswer(volume, "a", false, 1000, 500), 500u);
    EXPECT_EQ(script.Asked(), 1u) << "asking again at the same moment starts nothing";
}

TEST(OutputVolumeTest, ARecordingRefreshesOftenAndAnIdleRuntimeRarely) {
    ScriptedVolume script;
    OutputVolume volume(script.Query());
    script.answer = 1;
    script.release.Set();
    ASSERT_EQ(WaitForAnswer(volume, "a", false, 0, 1), 1u);
    volume.FreeBytes("a", false, 30000);
    EXPECT_EQ(script.Asked(), 1u) << "idle: a minute between two queries";
    // The recording starts: asked at once, then every few seconds.
    script.answer = 2;
    script.release.Set();
    ASSERT_EQ(WaitForAnswer(volume, "a", true, 30000, 2), 2u);
    volume.FreeBytes("a", true, 31000);
    EXPECT_EQ(script.Asked(), 2u);
    script.answer = 3;
    script.release.Set();
    ASSERT_EQ(WaitForAnswer(volume, "a", true, 35000, 3), 3u);
    EXPECT_EQ(script.Asked(), 3u);
}

TEST(OutputVolumeTest, AnotherFolderDropsTheOldFoldersAnswer) {
    ScriptedVolume script;
    OutputVolume volume(script.Query());
    volume.FreeBytes("old", false, 0);
    ASSERT_TRUE(script.started.Wait());
    EXPECT_EQ(volume.FreeBytes("new", false, 1), 0u);
    // The old folder's answer arrives now and is nobody's: the next query names the new folder.
    script.answer = 111;
    script.release.Set();
    ASSERT_TRUE(script.started.Wait());
    EXPECT_EQ(volume.FreeBytes("new", false, 2), 0u);
    script.answer = 222;
    script.release.Set();
    EXPECT_EQ(WaitForAnswer(volume, "new", false, 3, 222), 222u);
    EXPECT_EQ(script.asked, (std::vector<std::string>{"old", "new"}));
}

TEST(OutputVolumeTest, AQueryStuckInTheSystemDoesNotHoldTheShutdown) {
    // A synchronous wait for a pipe client is what a dead server's share looks like from here: a call that returns only
    // when somebody cancels it.
    const std::wstring name = L"\\\\.\\pipe\\ce_output_volume_" + std::to_wstring(GetCurrentProcessId());
    const HANDLE pipe = CreateNamedPipeW(name.c_str(), PIPE_ACCESS_INBOUND, PIPE_TYPE_BYTE | PIPE_WAIT, 1, 0, 64, 0,
                                         nullptr);
    ASSERT_NE(pipe, INVALID_HANDLE_VALUE);
    Event entered;
    std::atomic<DWORD> error{ERROR_SUCCESS};
    {
        OutputVolume volume([&](const std::string&, const std::atomic<bool>&) {
            entered.Set();
            if (!ConnectNamedPipe(pipe, nullptr))
                error = GetLastError();
            return uint64_t{1};
        });
        volume.FreeBytes("share", false, 0);
        ASSERT_TRUE(entered.Wait());
    }
    EXPECT_EQ(error.load(), static_cast<DWORD>(ERROR_OPERATION_ABORTED)) << "the destructor cancelled the call";
    CloseHandle(pipe);
}

TEST(OutputVolumeTest, WindowsAnswersForAFolderThatDoesNotExistYet) {
    OutputVolume volume;
    const std::string missing = (std::filesystem::temp_directory_path() / "ce_no_such_folder" / "captures").string();
    const ULONGLONG until = GetTickCount64() + kWaitMs;
    uint64_t seen = 0;
    while (seen == 0 && GetTickCount64() < until) {
        SwitchToThread();
        seen = volume.FreeBytes(missing, false, 0);
    }
    EXPECT_GT(seen, 0u);
}

TEST(OutputVolumeTest, AMissingFolderIsAnsweredByItsParentsUpToTheRoot) {
    EXPECT_EQ(ParentVolumeFolder(L"C:\\Videos\\Games\\"), L"C:\\Videos\\");
    EXPECT_EQ(ParentVolumeFolder(L"C:\\Videos\\"), L"C:\\");
    EXPECT_EQ(ParentVolumeFolder(L"C:\\"), L"");
    EXPECT_EQ(ParentVolumeFolder(L"\\\\nas\\media\\clips\\"), L"\\\\nas\\media\\");
    EXPECT_EQ(ParentVolumeFolder(L"\\\\nas\\media\\"), L"") << "a server without a share names no volume";
    EXPECT_EQ(ParentVolumeFolder(L"\\\\?\\C:\\clips\\"), L"\\\\?\\C:\\");
    EXPECT_EQ(ParentVolumeFolder(L"\\\\?\\C:\\"), L"");
    EXPECT_EQ(ParentVolumeFolder(L"\\\\?\\UNC\\nas\\media\\clips\\"), L"\\\\?\\UNC\\nas\\media\\");
    EXPECT_EQ(ParentVolumeFolder(L"\\\\?\\UNC\\nas\\media\\"), L"");
    EXPECT_EQ(ParentVolumeFolder(L""), L"");
}

}  // namespace
