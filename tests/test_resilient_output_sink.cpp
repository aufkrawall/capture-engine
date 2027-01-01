// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include <gtest/gtest.h>

#include "hang_limit.h"
#include "mediaengine/mux/resilient_output_sink.h"

#include <windows.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

extern "C" {
#include <libavformat/avio.h>
}

namespace {

bool SpoolExists(const std::filesystem::path& staging, const std::filesystem::path& spoolDirectory) {
    return std::filesystem::exists(ce::mux::SpoolPathForStaging(staging, spoolDirectory));
}

class ResilientOutputSinkTest : public ::testing::Test {
protected:
    void SetUp() override {
        static std::atomic<unsigned> sequence{0};
        directory_ = std::filesystem::temp_directory_path() /
                     (L"ce_output_sink_test_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
                      std::to_wstring(sequence.fetch_add(1)));
        std::filesystem::create_directories(directory_);
        staging_ = directory_ / L"capture_stage.mkv";
        std::ofstream(staging_, std::ios::binary).close();
        options_.spoolDirectory = directory_ / L"spool";
        options_.reconnectProbeIntervalMs = 0;
        LockTarget();
    }

    void LockTarget() {
        blocker_ = CreateFileW(staging_.c_str(), GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL, nullptr);
        ASSERT_NE(blocker_, INVALID_HANDLE_VALUE);
        ASSERT_TRUE(LockFile(blocker_, 0, 0, 0xFFFFFFFFu, 0xFFFFFFFFu));
    }

    void TearDown() override {
        UnblockTarget();
        std::error_code ec;
        std::filesystem::remove_all(directory_, ec);
    }

    void UnblockTarget() {
        if (blocker_ != INVALID_HANDLE_VALUE) {
            UnlockFile(blocker_, 0, 0, 0xFFFFFFFFu, 0xFFFFFFFFu);
            CloseHandle(blocker_);
            blocker_ = INVALID_HANDLE_VALUE;
        }
    }

    void WriteAndClose(ce::mux::ResilientOutputSink& sink) {
        AVIOContext* io = nullptr;
        ASSERT_EQ(sink.Open(staging_, &io, options_), 0);
        const auto* bytes = reinterpret_cast<const unsigned char*>(kPayload);
        avio_write(io, bytes, sizeof(kPayload) - 1);
        avio_flush(io);
        ASSERT_EQ(io->error, 0);
        ASSERT_TRUE(sink.WaitUntilTargetIdle(ce::test_support::kHangLimitMs));
        ASSERT_TRUE(sink.IsSpooling());
        ASSERT_EQ(sink.Close(&io), 0);
        ASSERT_TRUE(sink.HasPendingSpool());
        ASSERT_TRUE(SpoolExists(staging_, options_.spoolDirectory));
    }

    void ExpectRecoveryPayload() {
        UnblockTarget();
        const auto result = ce::mux::ReplaySpoolForStaging(staging_, options_.spoolDirectory);
        ASSERT_EQ(result.outcome, ce::mux::SpoolReplayOutcome::kReplayed) << result.detail;
        EXPECT_TRUE(result.finalized);
        EXPECT_EQ(result.finalFileSize, sizeof(kPayload) - 1);
        std::ifstream file(staging_, std::ios::binary);
        const std::string actual{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
        EXPECT_EQ(actual, kPayload);
        EXPECT_FALSE(SpoolExists(staging_, options_.spoolDirectory));
    }

    static void Write(ce::mux::ResilientOutputSink& sink, AVIOContext* io, const std::string& bytes) {
        avio_write(io, reinterpret_cast<const unsigned char*>(bytes.data()), static_cast<int>(bytes.size()));
        avio_flush(io);
        ASSERT_EQ(io->error, 0);
        ASSERT_TRUE(sink.WaitUntilTargetIdle(ce::test_support::kHangLimitMs));
    }

    std::string TargetBytes() const {
        std::ifstream file(staging_, std::ios::binary);
        return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    }

    // A v2 spool with one record of `payload` at target offset `base`, as the live writer leaves it: the 40-byte
    // header, then the record at the 64 KiB first-record offset. Returns the spool file size.
    uint64_t WriteOneRecordV2Spool(const std::string& payload, uint64_t base) {
        const auto spoolPath = ce::mux::SpoolPathForStaging(staging_, options_.spoolDirectory);
        std::filesystem::create_directories(spoolPath.parent_path());
        struct Header {
            uint32_t magic;
            uint32_t version;
            uint64_t baseFileSize;
            uint64_t logicalFileSize;
            uint32_t finalized;
            uint32_t reserved;
            uint64_t firstRecord;
        } header{0x4C505343u, 2u, base, base + payload.size(), 1u, 0u, 64ull * 1024ull};
        struct Record {
            uint32_t magic;
            uint32_t payloadBytes;
            uint64_t targetOffset;
        } record{0x524C5053u, static_cast<uint32_t>(payload.size()), base};
        std::ofstream out(spoolPath, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(&header), sizeof(header));
        out.seekp(64 * 1024);
        out.write(reinterpret_cast<const char*>(&record), sizeof(record));
        out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
        out.close();
        return std::filesystem::file_size(spoolPath);
    }

    // Damages the first-record field of a v2 spool header (behind the 32-byte common header).
    void PatchSpoolFirstRecord(uint64_t firstRecord) {
        const auto spoolPath = ce::mux::SpoolPathForStaging(staging_, options_.spoolDirectory);
        std::fstream file(spoolPath, std::ios::binary | std::ios::in | std::ios::out);
        file.seekp(32);
        file.write(reinterpret_cast<const char*>(&firstRecord), sizeof(firstRecord));
    }

    static constexpr char kPayload[] = "recording tail and trailer";
    std::filesystem::path directory_;
    std::filesystem::path staging_;
    ce::mux::ResilientOutputSink::Options options_;
    HANDLE blocker_ = INVALID_HANDLE_VALUE;
};

TEST_F(ResilientOutputSinkTest, RecoveryOwnsPendingSpoolAfterSinkDestruction) {
    {
        ce::mux::ResilientOutputSink sink;
        WriteAndClose(sink);
    }
    ExpectRecoveryPayload();
}

// The user's own folder: recovery is only told the usual one, because the setting may have changed since.
TEST_F(ResilientOutputSinkTest, RecoveryFindsASpoolInTheChosenFolder) {
    options_.chosenSpoolFolder = directory_ / L"another drive" / L"cache";
    const std::filesystem::path chosen = ce::mux::SpoolPathForStaging(staging_, options_.chosenSpoolFolder);
    {
        ce::mux::ResilientOutputSink sink;
        AVIOContext* io = nullptr;
        ASSERT_EQ(sink.Open(staging_, &io, options_), 0);
        Write(sink, io, kPayload);
        ASSERT_EQ(sink.Close(&io), 0);
        ASSERT_TRUE(sink.HasPendingSpool());
    }
    ASSERT_TRUE(std::filesystem::exists(chosen));
    EXPECT_FALSE(SpoolExists(staging_, options_.spoolDirectory));
    EXPECT_EQ(ce::mux::InspectSpool(staging_, options_.spoolDirectory), ce::mux::SpoolContent::kWholeFile);

    // The drive with the folder is not connected: the rest of the recording exists, so "there is none" would lose it.
    const std::filesystem::path away = directory_ / L"unplugged";
    std::filesystem::rename(directory_ / L"another drive", away);
    UnblockTarget();
    EXPECT_EQ(ce::mux::InspectSpool(staging_, options_.spoolDirectory), ce::mux::SpoolContent::kUnreadable);
    EXPECT_EQ(ce::mux::ReplaySpoolForStaging(staging_, options_.spoolDirectory).outcome,
              ce::mux::SpoolReplayOutcome::kSpoolUnreadable);

    std::filesystem::rename(away, directory_ / L"another drive");
    ExpectRecoveryPayload();
    EXPECT_FALSE(std::filesystem::exists(chosen));
    EXPECT_TRUE(std::filesystem::is_empty(options_.spoolDirectory)) << "the note about the place goes with the spool";
}

TEST_F(ResilientOutputSinkTest, CancellationAlsoDiscardsASpoolInTheChosenFolder) {
    options_.chosenSpoolFolder = directory_ / L"chosen";
    ce::mux::ResilientOutputSink sink;
    AVIOContext* io = nullptr;
    ASSERT_EQ(sink.Open(staging_, &io, options_), 0);
    Write(sink, io, kPayload);
    ASSERT_TRUE(SpoolExists(staging_, options_.chosenSpoolFolder));
    sink.Discard(&io);
    EXPECT_TRUE(std::filesystem::is_empty(options_.chosenSpoolFolder));
    EXPECT_TRUE(std::filesystem::is_empty(options_.spoolDirectory));
}

TEST_F(ResilientOutputSinkTest, AChosenFolderThatCannotBeUsedLeavesTheUsualOne) {
    const std::filesystem::path file = directory_ / L"a file";
    std::ofstream(file, std::ios::binary).close();
    const std::filesystem::path unusable[] = {file, L"relative", L"\\\\server\\share\\cache"};
    for (const std::filesystem::path& folder : unusable) {
        SCOPED_TRACE(folder.string());
        EXPECT_EQ(ce::mux::ChooseSpoolFolder(folder, options_.spoolDirectory), options_.spoolDirectory);
    }
    EXPECT_EQ(ce::mux::ChooseSpoolFolder({}, options_.spoolDirectory), options_.spoolDirectory);
    options_.chosenSpoolFolder = file;
    {
        ce::mux::ResilientOutputSink sink;
        WriteAndClose(sink);
    }
    ExpectRecoveryPayload();
}

// A note that cannot be read says nothing about the spool, and a note never leads to another file.
TEST_F(ResilientOutputSinkTest, ADamagedNoteIsNoAnswerAndDeletesNothingElse) {
    std::filesystem::create_directories(options_.spoolDirectory);
    const std::filesystem::path other = directory_ / L"other.txt";
    std::ofstream(other, std::ios::binary) << "keep";
    const std::filesystem::path note =
        ce::mux::SpoolPathForStaging(staging_, options_.spoolDirectory).replace_extension(L".place");
    // An embedded NUL: the path checks see the whole text, Win32 only the part in front of it - which is `other` here.
    std::wstring withEmbeddedNul = other.wstring();
    withEmbeddedNul += L'\0';
    withEmbeddedNul += L'\\';
    withEmbeddedNul += ce::mux::SpoolPathForStaging(staging_, options_.spoolDirectory).filename().wstring();
    for (const std::wstring& text : {std::wstring(), other.wstring(), withEmbeddedNul}) {
        std::ofstream(note, std::ios::binary)
            .write(reinterpret_cast<const char*>(text.data()), static_cast<std::streamsize>(text.size() * sizeof(wchar_t)));
        EXPECT_EQ(ce::mux::InspectSpool(staging_, options_.spoolDirectory), ce::mux::SpoolContent::kUnreadable);
        ce::mux::RemoveSpoolForStaging(staging_, options_.spoolDirectory);
        EXPECT_TRUE(std::filesystem::exists(other));
        EXPECT_FALSE(std::filesystem::exists(note));
    }
}

// The switch is about a destination that is slow. Without a spool a lost one would end the recording.
TEST_F(ResilientOutputSinkTest, ALostDestinationIsBridgedWithTheSlowDriveCacheOff) {
    options_.spoolForSlowTarget = false;
    {
        ce::mux::ResilientOutputSink sink;
        WriteAndClose(sink);
    }
    ExpectRecoveryPayload();
}

TEST_F(ResilientOutputSinkTest, OpeningNextRecordingPreservesPreviousRecoverySpool) {
    ce::mux::ResilientOutputSink sink;
    WriteAndClose(sink);
    const auto next = directory_ / L"next.mkv";
    std::ofstream(next, std::ios::binary).close();
    AVIOContext* io = nullptr;
    ASSERT_EQ(sink.Open(next, &io, options_), 0);
    EXPECT_TRUE(SpoolExists(staging_, options_.spoolDirectory));
    sink.Discard(&io);
    ExpectRecoveryPayload();
}

TEST_F(ResilientOutputSinkTest, RejectedNextOpenPreservesPreviousRecoverySpool) {
    ce::mux::ResilientOutputSink sink;
    WriteAndClose(sink);
    AVIOContext* io = nullptr;
    EXPECT_LT(sink.Open({}, &io, options_), 0);
    ExpectRecoveryPayload();
}

TEST_F(ResilientOutputSinkTest, ExplicitCancellationDiscardsPendingSpool) {
    ce::mux::ResilientOutputSink sink;
    WriteAndClose(sink);
    sink.Discard();
    EXPECT_FALSE(SpoolExists(staging_, options_.spoolDirectory));
}

TEST_F(ResilientOutputSinkTest, LiveReplayRetainsTheDestinationAndSupportsAnotherOutageAndTrailerPatch) {
    std::atomic<uint64_t> now = 1000;
    options_.nowMs = [&] { return now.load(); };
    options_.reconnectProbeIntervalMs = 100;
    ce::mux::ResilientOutputSink sink;
    AVIOContext* io = nullptr;
    ASSERT_EQ(sink.Open(staging_, &io, options_), 0);
    Write(sink, io, "first");
    ASSERT_TRUE(sink.IsSpooling());

    UnblockTarget();
    now += 100;
    Write(sink, io, "-second");
    ASSERT_FALSE(sink.IsSpooling());
    EXPECT_EQ(TargetBytes(), "first-second");
    EXPECT_FALSE(SpoolExists(staging_, options_.spoolDirectory));

    LockTarget();
    Write(sink, io, "-third");
    ASSERT_TRUE(sink.IsSpooling());
    UnblockTarget();
    now += 100;
    Write(sink, io, "-fourth");
    ASSERT_FALSE(sink.IsSpooling());

    ASSERT_EQ(avio_seek(io, 0, SEEK_SET), 0);
    Write(sink, io, "FIRST");
    const int64_t end = avio_size(io);
    ASSERT_EQ(end, 25);
    ASSERT_EQ(avio_seek(io, end, SEEK_SET), end);
    Write(sink, io, "-trailer");
    ASSERT_EQ(sink.Close(&io), 0);
    EXPECT_EQ(TargetBytes(), "FIRST-second-third-fourth-trailer");
    EXPECT_FALSE(sink.HasPendingSpool());
}

TEST_F(ResilientOutputSinkTest, FailedLiveReplayKeepsTheSpoolWritableUntilStorageReturns) {
    std::atomic<uint64_t> now = 1000;
    options_.nowMs = [&] { return now.load(); };
    options_.reconnectProbeIntervalMs = 100;
    ce::mux::ResilientOutputSink sink;
    AVIOContext* io = nullptr;
    ASSERT_EQ(sink.Open(staging_, &io, options_), 0);
    Write(sink, io, "first");
    now += 100;
    Write(sink, io, "-still-offline");
    ASSERT_TRUE(sink.IsSpooling());
    Write(sink, io, "-queued");
    UnblockTarget();
    now += 100;
    Write(sink, io, "-resumed");
    ASSERT_FALSE(sink.IsSpooling());
    Write(sink, io, "-direct");
    ASSERT_EQ(sink.Close(&io), 0);
    EXPECT_EQ(TargetBytes(), "first-still-offline-queued-resumed-direct");
}

TEST_F(ResilientOutputSinkTest, ReplayRejectsMalformedRecordOffsetBeyondSignedMax) {
    const std::filesystem::path spoolPath = ce::mux::SpoolPathForStaging(staging_, options_.spoolDirectory);
    std::filesystem::create_directories(spoolPath.parent_path());
    std::ofstream out(spoolPath, std::ios::binary);
    struct Header {
        uint32_t magic = 0x4C505343u;
        uint32_t version = 1u;
        uint64_t baseFileSize = 0;
        uint64_t logicalFileSize = 100;
        uint32_t finalized = 1;
        uint32_t reserved = 0;
    } hdr;
    out.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
    struct Record {
        uint32_t magic = 0x524C5053u;
        uint32_t payloadBytes = 10;
        uint64_t targetOffset = 0xFFFFFFFFFFFFFFFEull;
    } rec;
    out.write(reinterpret_cast<const char*>(&rec), sizeof(rec));
    char payload[10] = "123456789";
    out.write(payload, sizeof(payload));
    out.close();

    UnblockTarget();
    const ce::mux::SpoolReplayResult result = ce::mux::ReplaySpoolForStaging(staging_, options_.spoolDirectory);
    EXPECT_EQ(result.outcome, ce::mux::SpoolReplayOutcome::kCorruptSpool);
}

TEST_F(ResilientOutputSinkTest, OnlyAnUnfinalizedCrashSpoolCanEndWithAPartialRecordHeader) {
    const auto spoolPath = ce::mux::SpoolPathForStaging(staging_, options_.spoolDirectory);
    std::filesystem::create_directories(spoolPath.parent_path());
    UnblockTarget();
    const auto writeSpool = [&](uint32_t finalized) {
        // Version 1 header followed by a partial record header from an interrupted append.
        const uint32_t words[] = {0x4C505343u, 1u, 0u, 0u, 0u, 0u, finalized, 0u, 0x524C5053u};
        std::ofstream file(spoolPath, std::ios::binary | std::ios::trunc);
        file.write(reinterpret_cast<const char*>(words), sizeof(words));
    };

    writeSpool(1);
    EXPECT_EQ(ce::mux::ReplaySpoolForStaging(staging_, options_.spoolDirectory).outcome,
              ce::mux::SpoolReplayOutcome::kCorruptSpool);
    EXPECT_TRUE(std::filesystem::exists(spoolPath));

    writeSpool(0);
    EXPECT_EQ(ce::mux::ReplaySpoolForStaging(staging_, options_.spoolDirectory).outcome,
              ce::mux::SpoolReplayOutcome::kReplayed);
    EXPECT_FALSE(std::filesystem::exists(spoolPath));
}

// A damaged v2 header that names its first record exactly at the end of the spool: no record would be replayed, so
// the replay must refuse before it truncates the destination - the spool is the only copy of what follows the base.
TEST_F(ResilientOutputSinkTest, ReplayRefusesAV2SpoolWhoseFirstRecordIsExactlyAtItsEnd) {
    UnblockTarget();
    const std::string original = "KEEP-ORIGINAL-CONTENT";
    { std::ofstream target(staging_, std::ios::binary | std::ios::trunc); target << original; }
    const uint64_t spoolSize = WriteOneRecordV2Spool("spooled tail", 4);
    PatchSpoolFirstRecord(spoolSize);
    const auto result = ce::mux::ReplaySpoolForStaging(staging_, options_.spoolDirectory);
    EXPECT_EQ(result.outcome, ce::mux::SpoolReplayOutcome::kCorruptSpool);
    EXPECT_EQ(TargetBytes(), original) << "the destination must not be truncated before the damage is seen";
    EXPECT_TRUE(SpoolExists(staging_, options_.spoolDirectory)) << "the spool stays for a later attempt";
}

TEST_F(ResilientOutputSinkTest, ReplayRefusesAV2SpoolWhoseFirstRecordIsBeyondItsEnd) {
    UnblockTarget();
    const std::string original = "KEEP-ORIGINAL-CONTENT";
    { std::ofstream target(staging_, std::ios::binary | std::ios::trunc); target << original; }
    const uint64_t spoolSize = WriteOneRecordV2Spool("spooled tail", 4);
    PatchSpoolFirstRecord(spoolSize + 4096);
    const auto result = ce::mux::ReplaySpoolForStaging(staging_, options_.spoolDirectory);
    EXPECT_EQ(result.outcome, ce::mux::SpoolReplayOutcome::kCorruptSpool);
    EXPECT_EQ(TargetBytes(), original) << "the destination must not be truncated before the damage is seen";
    EXPECT_TRUE(SpoolExists(staging_, options_.spoolDirectory)) << "the spool stays for a later attempt";
}

// The one v2 cursor past its own end that is genuine: a spool that was created and never took a record.
TEST_F(ResilientOutputSinkTest, ReplayKeepsAFreshHeaderOnlyV2Spool) {
    UnblockTarget();
    const std::string original = "KEEP";
    { std::ofstream target(staging_, std::ios::binary | std::ios::trunc); target << original; }
    const auto spoolPath = ce::mux::SpoolPathForStaging(staging_, options_.spoolDirectory);
    std::filesystem::create_directories(spoolPath.parent_path());
    struct Header {
        uint32_t magic;
        uint32_t version;
        uint64_t baseFileSize;
        uint64_t logicalFileSize;
        uint32_t finalized;
        uint32_t reserved;
        uint64_t firstRecord;
    } header{0x4C505343u, 2u, 4u, 4u, 0u, 0u, 64ull * 1024ull};
    { std::ofstream out(spoolPath, std::ios::binary | std::ios::trunc);
      out.write(reinterpret_cast<const char*>(&header), sizeof(header)); }
    const auto result = ce::mux::ReplaySpoolForStaging(staging_, options_.spoolDirectory);
    EXPECT_EQ(result.outcome, ce::mux::SpoolReplayOutcome::kReplayed) << result.detail;
    EXPECT_EQ(result.replayedRecords, 0u);
    EXPECT_EQ(TargetBytes(), original);
    EXPECT_FALSE(SpoolExists(staging_, options_.spoolDirectory));
}

// Version 1 names no first record: its records would start right behind the 32-byte header, which a header-only
// spool ends at - exact EOF is genuine there and keeps replaying.
TEST_F(ResilientOutputSinkTest, ReplayKeepsAHeaderOnlyV1Spool) {
    UnblockTarget();
    const std::string original = "KEEP";
    { std::ofstream target(staging_, std::ios::binary | std::ios::trunc); target << original; }
    const auto spoolPath = ce::mux::SpoolPathForStaging(staging_, options_.spoolDirectory);
    std::filesystem::create_directories(spoolPath.parent_path());
    struct Header {
        uint32_t magic;
        uint32_t version;
        uint64_t baseFileSize;
        uint64_t logicalFileSize;
        uint32_t finalized;
        uint32_t reserved;
    } header{0x4C505343u, 1u, 4u, 4u, 0u, 0u};
    { std::ofstream out(spoolPath, std::ios::binary | std::ios::trunc);
      out.write(reinterpret_cast<const char*>(&header), sizeof(header)); }
    const auto result = ce::mux::ReplaySpoolForStaging(staging_, options_.spoolDirectory);
    EXPECT_EQ(result.outcome, ce::mux::SpoolReplayOutcome::kReplayed) << result.detail;
    EXPECT_EQ(result.replayedRecords, 0u);
    EXPECT_EQ(TargetBytes(), original);
    EXPECT_FALSE(SpoolExists(staging_, options_.spoolDirectory));
}

}  // namespace
