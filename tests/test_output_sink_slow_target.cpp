// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
//
// A destination that takes the recording too slowly, stops answering or comes and goes. The muxer must never wait for
// it while the local disk has room, and the file must be the one that direct writing gives.
#include <gtest/gtest.h>

#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <random>
#include <string>
#include <thread>

#include "common/platform/raii_helpers.h"
#include "hang_limit.h"
#include "mediaengine/mux/resilient_output_sink.h"

extern "C" {
#include <libavformat/avio.h>
}

namespace {

using ce::mux::ResilientOutputSink;
using ce::test_support::kHangLimit;
using ce::test_support::kHangLimitMs;

// Holds the destination's thread in front of a write, like a drive that does not answer.
class TargetGate {
public:
    void Pass() {
        std::unique_lock<std::mutex> lock(mutex_);
        waiting_ = true;
        changed_.notify_all();
        changed_.wait(lock, [this] { return allowed_ != 0; });
        waiting_ = false;
        if (allowed_ > 0)
            --allowed_;
    }
    void Allow(int writes) {
        std::lock_guard<std::mutex> lock(mutex_);
        allowed_ = writes;
        changed_.notify_all();
    }
    void Open() {
        Allow(-1);
    }
    // The thread stands in front of the gate and every allowed write is through.
    bool WaitUntilHeld() {
        std::unique_lock<std::mutex> lock(mutex_);
        return changed_.wait_for(lock, kHangLimit, [this] { return waiting_ && allowed_ == 0; });
    }
    // The same without waiting, for polling loops that advance a fake clock meanwhile.
    bool IsHeld() {
        std::lock_guard<std::mutex> lock(mutex_);
        return waiting_ && allowed_ == 0;
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    int allowed_ = 0;  // -1: every write
    bool waiting_ = false;
};

std::string ReadAll(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

class SlowTargetTest : public ::testing::Test {
protected:
    void SetUp() override {
        static std::atomic<unsigned> sequence{0};
        directory_ =
            std::filesystem::temp_directory_path() / (L"ce_slow_target_" + std::to_wstring(GetCurrentProcessId()) +
                                                      L"_" + std::to_wstring(sequence.fetch_add(1)));
        std::filesystem::create_directories(directory_);
        staging_ = directory_ / L"capture_stage.mp4";
        std::ofstream(staging_, std::ios::binary).close();
        options_.spoolDirectory = directory_ / L"spool";
        options_.memoryBacklogBytes = 100;
        options_.reconnectProbeIntervalMs = 0;
        options_.spoolOnTargetVolume = true;
        options_.beforeTargetWrite = [this] { gate_.Pass(); };
    }

    void TearDown() override {
        gate_.Open();
        retireGate_.Open();  // a test that failed while the retirement flush was held must not hang the discard
        sink_.Discard();
        std::error_code ec;
        std::filesystem::remove_all(directory_, ec);
    }

    void Open() {
        ASSERT_EQ(sink_.Open(staging_, &io_, options_), 0);
    }

    // Writes at `offset`, and to what the finished file must be.
    void WriteAt(size_t offset, const std::string& bytes) {
        ASSERT_EQ(avio_seek(io_, static_cast<int64_t>(offset), SEEK_SET), static_cast<int64_t>(offset));
        avio_write(io_, reinterpret_cast<const unsigned char*>(bytes.data()), static_cast<int>(bytes.size()));
        avio_flush(io_);
        ASSERT_EQ(io_->error, 0);
        if (expected_.size() < offset + bytes.size())
            expected_.resize(offset + bytes.size());
        expected_.replace(offset, bytes.size(), bytes);
    }

    void Append(size_t size) {
        std::string bytes(size, '\0');
        for (char& byte : bytes)
            byte = static_cast<char>(random_());
        WriteAt(expected_.size(), bytes);
    }

    bool SpoolExists() const {
        return std::filesystem::exists(ce::mux::SpoolPathForStaging(staging_, options_.spoolDirectory));
    }

    // What the next start finds when this process ends now.
    ce::mux::SpoolReplayResult RecoverCopyOfNow(std::string* recovered) {
        const std::filesystem::path staging = directory_ / L"crashed" / L"capture_stage.mp4";
        const std::filesystem::path spoolDirectory = directory_ / L"crashed_spool";
        std::filesystem::create_directories(staging.parent_path());
        std::filesystem::create_directories(spoolDirectory);
        CopySharing(staging_, staging);
        CopySharing(ce::mux::SpoolPathForStaging(staging_, options_.spoolDirectory),
                    ce::mux::SpoolPathForStaging(staging, spoolDirectory));
        const ce::mux::SpoolReplayResult result = ce::mux::ReplaySpoolForStaging(staging, spoolDirectory);
        *recovered = ReadAll(staging);
        return result;
    }

    static void CopySharing(const std::filesystem::path& from, const std::filesystem::path& to) {
        HANDLE source = CreateFileW(from.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        ASSERT_NE(source, INVALID_HANDLE_VALUE);
        LARGE_INTEGER size{};
        EXPECT_TRUE(GetFileSizeEx(source, &size));
        std::string bytes(static_cast<size_t>(size.QuadPart), '\0');
        DWORD got = 0;
        EXPECT_TRUE(bytes.empty() || ReadFile(source, bytes.data(), static_cast<DWORD>(bytes.size()), &got, nullptr));
        CloseHandle(source);
        EXPECT_EQ(got, bytes.size());
        std::ofstream(to, std::ios::binary).write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }

    TargetGate gate_;
    TargetGate retireGate_;  // holds the retirement flush open in the failed-flush test
    std::filesystem::path directory_;
    std::filesystem::path staging_;
    ce::mux::ResilientOutputSinkOptions options_;
    ResilientOutputSink sink_;
    AVIOContext* io_ = nullptr;
    std::string expected_;
    std::minstd_rand random_{20261230};
};

TEST_F(SlowTargetTest, TheMuxerGoesOnWhileTheDestinationTakesNothing) {
    Open();
    for (int i = 0; i < 40; ++i)
        Append(5000);  // returns although not one byte has reached the destination
    ASSERT_TRUE(gate_.WaitUntilHeld());
    WriteAt(10, "a header patched while it still waits");
    Append(700);
    EXPECT_TRUE(sink_.IsSpooling());
    EXPECT_GE(sink_.BacklogBytes(), 190000u);
    EXPECT_EQ(std::filesystem::file_size(staging_), 0u);

    gate_.Open();
    ASSERT_TRUE(sink_.WaitUntilTargetIdle(kHangLimitMs));
    EXPECT_FALSE(sink_.IsSpooling()) << "it has caught up, so the recording goes there directly again";
    EXPECT_FALSE(SpoolExists());
    EXPECT_TRUE(ReadAll(staging_) == expected_);

    Append(50);
    WriteAt(0, "trailer patch");
    EXPECT_EQ(sink_.Close(&io_), 0);
    EXPECT_FALSE(sink_.HasPendingSpool());
    EXPECT_FALSE(sink_.SpoolExhausted());
    EXPECT_TRUE(ReadAll(staging_) == expected_);
}

TEST_F(SlowTargetTest, AShortPauseNeverTouchesTheLocalDisk) {
    options_.memoryBacklogBytes = 100000;
    Open();
    for (int i = 0; i < 9; ++i)
        Append(10000);
    EXPECT_EQ(sink_.BacklogBytes(), 90000u);
    gate_.Open();
    EXPECT_EQ(sink_.Close(&io_), 0);
    EXPECT_FALSE(sink_.UsedSpool());
    EXPECT_TRUE(ReadAll(staging_) == expected_);
}

TEST_F(SlowTargetTest, TheStopWaitsForTheRestAndReportsThatItMoves) {
    std::atomic<int> progress = 0;
    options_.onDrainProgress = [&] {
        ++progress;
        gate_.Allow(1);
    };
    options_.onRefreshDeadline = [&] {
        if (progress == 0)
            gate_.Allow(1);
    };
    Open();
    for (int i = 0; i < 3; ++i) {
        Append(3000);
        WriteAt(static_cast<size_t>(i), "x");  // apart, so that they stay separate writes
    }
    EXPECT_EQ(sink_.Close(&io_), 0);
    EXPECT_GT(progress, 1);
    EXPECT_TRUE(ReadAll(staging_) == expected_);
    EXPECT_FALSE(SpoolExists());
}

TEST_F(SlowTargetTest, AnInterruptedRecordingIsWholeAtEveryPointOfTheBacklog) {
    options_.spoolGiveBackBytes = 20000;  // the spool also drops its front in between
    Open();
    for (int i = 0; i < 30; ++i) {
        Append(4000);
        if (i % 7 == 3)
            WriteAt(random_() % expected_.size(), "patched in between");
    }
    for (int passed = 0; passed < 25; ++passed) {
        SCOPED_TRACE(passed);
        ASSERT_TRUE(gate_.WaitUntilHeld());
        ASSERT_TRUE(sink_.IsSpooling());
        std::string recovered;
        const auto result = RecoverCopyOfNow(&recovered);
        ASSERT_EQ(result.outcome, ce::mux::SpoolReplayOutcome::kReplayed) << result.detail;
        EXPECT_FALSE(result.finalized);
        ASSERT_TRUE(recovered == expected_);
        gate_.Allow(1);
        Append(3000);
        WriteAt(random_() % expected_.size(), "p");
    }
    gate_.Open();
    EXPECT_EQ(sink_.Close(&io_), 0);
    EXPECT_TRUE(ReadAll(staging_) == expected_);
}

TEST_F(SlowTargetTest, TheSpoolGivesBackWhatTheDestinationHas) {
    options_.spoolGiveBackBytes = 4 * 1024 * 1024;
    Open();
    for (int i = 0; i < 24; ++i)
        Append(1024 * 1024);
    // Random bytes turn into zeros where the disk space was given back. The allocated size says so too, but only once
    // Windows has written its cache.
    const auto firstMegabytesAreGone = [this] {
        const std::filesystem::path copy = directory_ / L"spool_copy";
        CopySharing(ce::mux::SpoolPathForStaging(staging_, options_.spoolDirectory), copy);
        const std::string bytes = ReadAll(copy).substr(64 * 1024, 12 * 1024 * 1024);
        return bytes.size() == 12 * 1024 * 1024 && bytes.find_first_not_of('\0') == std::string::npos;
    };
    ASSERT_TRUE(gate_.WaitUntilHeld());
    EXPECT_FALSE(firstMegabytesAreGone());
    gate_.Allow(20);
    ASSERT_TRUE(gate_.WaitUntilHeld());
    ASSERT_TRUE(sink_.IsSpooling());
    EXPECT_TRUE(firstMegabytesAreGone());
    std::string recovered;
    EXPECT_EQ(RecoverCopyOfNow(&recovered).outcome, ce::mux::SpoolReplayOutcome::kReplayed);
    EXPECT_TRUE(recovered == expected_);
}

// A failed flush that retires the spool loses the destination even when the muxer appended while the flush ran:
// what the destination took is unconfirmed then, so the whole spool is written again from its durable base.
TEST_F(SlowTargetTest, AFailedRetirementFlushLosesTheDestinationAndRewindsTheSpool) {
    std::atomic<uint64_t> now = 1000;
    options_.nowMs = [&] { return now.load(); };
    options_.reconnectProbeIntervalMs = 100;
    options_.memoryBacklogBytes = 1024 * 1024;
    // The retirement flush waits at retireGate_ (held open while the muxer appends) and fails when told to; the
    // gate is opened again in TearDown, so a failed test cannot hang the discard.
    std::atomic<bool> failRetireFlush = false;
    std::atomic<int> flushes = 0;
    options_.beforeRetireFlush = [&] {
        ++flushes;
        retireGate_.Pass();
        if (failRetireFlush.load()) {
            SetLastError(ERROR_WRITE_FAULT);
            return false;
        }
        return true;
    };
    // The sink's worker runs the callbacks above until it is stopped, and TearDown discards only after this body
    // has returned - too late for the atomics they capture. Stop the worker first, on every exit path, with the
    // gates opened so a held callback cannot hang the discard (the same order TearDown uses).
    const auto stopWorker = ce::make_scope_guard([this] {
        gate_.Open();
        retireGate_.Open();
        sink_.Discard();
    });
    Open();
    gate_.Open();
    Append(4000);  // straight to the destination, in front of the spool's base
    ASSERT_TRUE(sink_.WaitUntilTargetIdle(kHangLimitMs));
    HANDLE blocker = CreateFileW(staging_.c_str(), GENERIC_READ | GENERIC_WRITE,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(blocker, INVALID_HANDLE_VALUE);
    ASSERT_TRUE(LockFile(blocker, 0, 0, 0xFFFFFFFFu, 0xFFFFFFFFu));  // the destination is lost
    Append(5000);                                                   // fails over to the spool
    ASSERT_TRUE(sink_.WaitUntilTargetIdle(kHangLimitMs));
    ASSERT_TRUE(sink_.IsSpooling());
    ASSERT_TRUE(UnlockFile(blocker, 0, 0, 0xFFFFFFFFu, 0xFFFFFFFFu));
    CloseHandle(blocker);
    // The destination returns, takes the spool down and retires it: the flush is held open.
    for (const auto start = std::chrono::steady_clock::now(); !retireGate_.IsHeld();) {
        ASSERT_LT(std::chrono::steady_clock::now() - start, kHangLimit);
        now += options_.reconnectProbeIntervalMs;
        std::this_thread::yield();
    }
    Append(3000);    // the muxer appends while the flush runs
    gate_.Allow(0);  // hold the destination's next write, so the rewind is observable
    failRetireFlush = true;
    retireGate_.Allow(1);  // the flush fails
    // The destination is lost and opened again, truncated back to the spool's base; the whole spool is rewritten
    // from there, and that rewrite stands in front of the gate.
    for (const auto start = std::chrono::steady_clock::now(); !gate_.IsHeld();) {
        ASSERT_LT(std::chrono::steady_clock::now() - start, kHangLimit);
        now += options_.reconnectProbeIntervalMs;
        std::this_thread::yield();
    }
    EXPECT_EQ(std::filesystem::file_size(staging_), 4000u) << "the destination was rewound to the spool's base";
    failRetireFlush = false;
    retireGate_.Open();
    gate_.Open();
    ASSERT_TRUE(sink_.WaitUntilTargetIdle(kHangLimitMs));
    EXPECT_FALSE(sink_.IsSpooling());
    EXPECT_FALSE(SpoolExists());
    EXPECT_EQ(flushes.load(), 2);
    EXPECT_EQ(sink_.Close(&io_), 0);
    EXPECT_FALSE(sink_.HasPendingSpool());
    EXPECT_TRUE(ReadAll(staging_) == expected_);
}

TEST_F(SlowTargetTest, AFullLocalDiskMakesTheMuxerWaitInsteadOfEndingTheRecording) {
    options_.maxLiveSpoolBytes = 20000;
    std::atomic<bool> waited = false;
    options_.onRefreshDeadline = [&] { waited = true; };
    Open();
    std::thread muxer([this] {
        for (int i = 0; i < 30; ++i)
            Append(3000);
    });
    ASSERT_TRUE(gate_.WaitUntilHeld());
    for (const auto start = std::chrono::steady_clock::now(); !waited;) {
        ASSERT_LT(std::chrono::steady_clock::now() - start, kHangLimit);
        std::this_thread::yield();
    }
    EXPECT_LE(sink_.BacklogBytes(), 20000u);
    gate_.Open();
    muxer.join();
    EXPECT_FALSE(sink_.SpoolExhausted());
    EXPECT_EQ(sink_.Close(&io_), 0);
    EXPECT_TRUE(ReadAll(staging_) == expected_);
}

// Something else fills the local disk during the stall. The destination is only slow, so the recording goes on.
TEST_F(SlowTargetTest, ALocalDiskThatFailsMeanwhileDoesNotEndTheRecording) {
    std::atomic<bool> waited = false;
    options_.onRefreshDeadline = [&] { waited = true; };
    Open();
    for (int i = 0; i < 10; ++i)
        Append(3000);
    ASSERT_TRUE(gate_.WaitUntilHeld());
    ASSERT_TRUE(sink_.IsSpooling());
    // Everything behind the present end of the spool refuses to be written.
    HANDLE spool = CreateFileW(ce::mux::SpoolPathForStaging(staging_, options_.spoolDirectory).c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(spool, INVALID_HANDLE_VALUE);
    const DWORD end = GetFileSize(spool, nullptr);
    ASSERT_TRUE(LockFile(spool, end, 0, 0x7FFFFFFFu, 0));
    std::thread muxer([this] {
        for (int i = 0; i < 10; ++i)
            Append(3000);
    });
    for (const auto start = std::chrono::steady_clock::now(); !waited;) {
        ASSERT_LT(std::chrono::steady_clock::now() - start, kHangLimit);
        std::this_thread::yield();
    }
    gate_.Open();
    muxer.join();
    UnlockFile(spool, end, 0, 0x7FFFFFFFu, 0);
    CloseHandle(spool);
    EXPECT_EQ(sink_.Close(&io_), 0);
    EXPECT_FALSE(sink_.HasPendingSpool());
    EXPECT_FALSE(SpoolExists());
    EXPECT_TRUE(ReadAll(staging_) == expected_);
}

TEST_F(SlowTargetTest, NoSpoolOnTheDestinationsOwnDisk) {
    options_.spoolOnTargetVolume = false;
    options_.memoryBacklogBytes = 10000;
    Open();
    std::thread muxer([this] {
        for (int i = 0; i < 20; ++i)
            Append(3000);
    });
    ASSERT_TRUE(gate_.WaitUntilHeld());
    gate_.Open();
    muxer.join();
    EXPECT_EQ(sink_.Close(&io_), 0);
    EXPECT_FALSE(sink_.UsedSpool());
    EXPECT_TRUE(ReadAll(staging_) == expected_);
}

TEST_F(SlowTargetTest, NoSpoolWhenTheUserTurnedItOff) {
    options_.spoolForSlowTarget = false;
    options_.memoryBacklogBytes = 10000;
    Open();
    std::thread muxer([this] {
        for (int i = 0; i < 20; ++i)
            Append(3000);
    });
    ASSERT_TRUE(gate_.WaitUntilHeld());
    gate_.Open();
    muxer.join();
    EXPECT_EQ(sink_.Close(&io_), 0);
    EXPECT_FALSE(sink_.UsedSpool());
    EXPECT_TRUE(ReadAll(staging_) == expected_);
}

TEST_F(SlowTargetTest, TheBacklogWaitsInTheChosenFolderAndLeavesNothingThere) {
    options_.chosenSpoolFolder = directory_ / L"chosen";
    Open();
    for (int i = 0; i < 10; ++i)
        Append(5000);
    EXPECT_TRUE(std::filesystem::exists(ce::mux::SpoolPathForStaging(staging_, options_.chosenSpoolFolder)));
    EXPECT_FALSE(SpoolExists());
    gate_.Open();
    ASSERT_TRUE(sink_.WaitUntilTargetIdle(kHangLimitMs));
    EXPECT_FALSE(sink_.IsSpooling());
    EXPECT_TRUE(std::filesystem::is_empty(options_.chosenSpoolFolder));
    EXPECT_TRUE(std::filesystem::is_empty(options_.spoolDirectory));
    EXPECT_EQ(sink_.Close(&io_), 0);
    EXPECT_TRUE(ReadAll(staging_) == expected_);
}

// A pipe nobody reads blocks a write in the kernel, as a dead share does.
TEST_F(SlowTargetTest, AWriteThatNeverReturnsIsGivenUp) {
    const std::wstring name = L"\\\\.\\pipe\\ce_slow_target_" + std::to_wstring(GetCurrentProcessId());
    HANDLE pipe =
        CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_WAIT, 1, 4096, 4096, 0, nullptr);
    ASSERT_NE(pipe, INVALID_HANDLE_VALUE);
    std::atomic<uint64_t> now = 1000;
    options_.nowMs = [&] { return now.load(); };
    options_.memoryBacklogBytes = 1024 * 1024;
    gate_.Open();
    ASSERT_EQ(sink_.Open(name, &io_, options_), 0);
    Append(200000);
    EXPECT_FALSE(sink_.UsedSpool());
    now += ce::mux::kTargetIoTimeoutMs;
    // The write may not have begun yet; then its deadline starts now.
    for (const auto start = std::chrono::steady_clock::now(); !sink_.UsedSpool();) {
        ASSERT_LT(std::chrono::steady_clock::now() - start, kHangLimit);
        now += ce::mux::kTargetIoTimeoutMs;
        Append(1);
        std::this_thread::yield();
    }
    EXPECT_TRUE(sink_.IsSpooling());
    EXPECT_EQ(sink_.Close(&io_), 0);
    EXPECT_TRUE(sink_.HasPendingSpool());
    CloseHandle(pipe);
}

TEST_F(SlowTargetTest, CancellingEndsAWriteThatNeverReturns) {
    const std::wstring name = L"\\\\.\\pipe\\ce_slow_cancel_" + std::to_wstring(GetCurrentProcessId());
    HANDLE pipe =
        CreateNamedPipeW(name.c_str(), PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_WAIT, 1, 4096, 4096, 0, nullptr);
    ASSERT_NE(pipe, INVALID_HANDLE_VALUE);
    gate_.Open();
    ASSERT_EQ(sink_.Open(name, &io_, options_), 0);
    Append(200000);
    sink_.Discard(&io_);  // hangs here when the write is not cancelled
    EXPECT_FALSE(sink_.IsOpen());
    CloseHandle(pipe);
}

// Pauses, losses and returns in any order, with patches anywhere in the file.
TEST_F(SlowTargetTest, AnyMixOfPausesAndLossesGivesTheSameFile) {
    for (unsigned round = 0; round < 12; ++round) {
        SCOPED_TRACE(round);
        random_.seed(round + 1);
        expected_.clear();
        std::ofstream(staging_, std::ios::binary | std::ios::trunc).close();
        options_.reconnectProbeIntervalMs = 1;
        options_.spoolGiveBackBytes = 30000;
        options_.memoryBacklogBytes = 5000;
        Open();
        HANDLE blocker = CreateFileW(staging_.c_str(), GENERIC_READ | GENERIC_WRITE,
                                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                     FILE_ATTRIBUTE_NORMAL, nullptr);
        ASSERT_NE(blocker, INVALID_HANDLE_VALUE);
        bool locked = false;
        const auto toggleLoss = [&] {
            if (locked)
                EXPECT_TRUE(UnlockFile(blocker, 0, 0, 0xFFFFFFFFu, 0xFFFFFFFFu));
            else
                EXPECT_TRUE(LockFile(blocker, 0, 0, 0xFFFFFFFFu, 0xFFFFFFFFu));
            locked = !locked;
        };
        for (int step = 0; step < 300; ++step) {
            const unsigned choice = random_() % 100;
            if (choice < 60)
                Append(1 + random_() % 3000);
            else if (choice < 80 && !expected_.empty())
                WriteAt(random_() % expected_.size(), std::string(1 + random_() % 200, 'p'));
            else if (choice < 90)
                gate_.Allow(static_cast<int>(random_() % 5));
            else if (choice < 95)
                gate_.Open();
            else
                toggleLoss();
            if (HasFatalFailure())
                break;
        }
        if (locked)
            toggleLoss();
        CloseHandle(blocker);
        gate_.Open();
        EXPECT_EQ(sink_.Close(&io_), 0);
        EXPECT_FALSE(sink_.HasPendingSpool());
        EXPECT_TRUE(ReadAll(staging_) == expected_);
        EXPECT_FALSE(SpoolExists());
        gate_.Allow(0);
    }
}

}  // namespace
