// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include <gtest/gtest.h>

#include "mediaengine/mux/recording_recovery.h"
#include "mediaengine/mux/resilient_output_sink.h"
#include "tests/recording_fixture.h"
#include "tests/running_test_folder.h"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

// What the repair of an interrupted recording must never do: delete the only copy of something it could not read.
namespace {
using ce::media::RecoveryOutcome;
using ce::media::RecoveryReport;
using namespace ce::test::recording;

class RecordingRecoveryFailureTest : public ::testing::Test {
protected:
    void SetUp() override {
        directory_ = ce::test_support::RunningTestFolder("recovery");
        std::filesystem::create_directories(directory_);
    }
    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(directory_, ec);
    }

    // A crashed recording's bytes, or empty (with `skip` set) when this FFmpeg build cannot make one.
    Bytes Crashed(const wchar_t* extension, const std::vector<TrackSpec>& tracks, std::string* skip) const {
        const std::filesystem::path path = directory_ / (std::wstring(L"fixture.") + extension);
        const std::string muxer = std::wstring(extension) == L"mp4" ? "mp4" : "matroska";
        if (!WriteCrashedRecording(path, muxer.c_str(), ce::config::Mp4Mode::kFragmented, tracks, skip))
            return {};
        Bytes bytes = ReadBytes(path);
        std::filesystem::remove(path);
        return bytes;
    }
    std::filesystem::path Save(const Bytes& bytes, const wchar_t* extension) const {
        const std::filesystem::path path = directory_ / (std::wstring(L"capture_stage_1_p1_s1.") + extension);
        std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()),
                                                    static_cast<std::streamsize>(bytes.size()));
        return path;
    }
    std::vector<std::filesystem::path> FilesNamed(const std::wstring& prefix) const {
        std::vector<std::filesystem::path> files;
        for (const auto& entry : std::filesystem::directory_iterator(directory_)) {
            if (entry.path().filename().wstring().rfind(prefix, 0) == 0)
                files.push_back(entry.path());
        }
        return files;
    }
    std::filesystem::path SpoolDirectory() const { return directory_ / L"spool"; }

    // The spool of `staging`: version 1 header, one record per chunk, then `tail` as it is.
    std::filesystem::path WriteSpool(const std::filesystem::path& staging, uint64_t base, const Bytes& content,
                                     const Bytes& tail) const {
        const std::filesystem::path path = ce::mux::SpoolPathForStaging(staging, SpoolDirectory());
        std::filesystem::create_directories(path.parent_path());
        std::ofstream file(path, std::ios::binary);
        const auto put = [&file](const auto& value) {
            file.write(reinterpret_cast<const char*>(&value), sizeof(value));
        };
        put(uint32_t{0x4C505343u});
        put(uint32_t{1});
        put(base);
        put(base + content.size());
        put(uint32_t{1});  // finalized
        put(uint32_t{0});
        constexpr size_t kChunk = 32768;
        for (size_t offset = 0; offset < content.size(); offset += kChunk) {
            const uint32_t size = static_cast<uint32_t>(std::min(kChunk, content.size() - offset));
            put(uint32_t{0x524C5053u});
            put(size);
            put(base + offset);
            file.write(reinterpret_cast<const char*>(content.data() + offset), size);
        }
        file.write(reinterpret_cast<const char*>(tail.data()), static_cast<std::streamsize>(tail.size()));
        return path;
    }

    std::filesystem::path directory_;
};

// FFmpeg ends a file whose storage fails like a file that is over. Whichever read fails, in the pass that plans the cut
// or in the one that copies, the recording is still there afterwards and nothing claims to be its repaired version.
TEST_F(RecordingRecoveryFailureTest, AFailedReadInEitherPassKeepsTheOriginal) {
    for (const wchar_t* extension : {L"mkv", L"mp4"}) {
        SCOPED_TRACE(extension == std::wstring(L"mkv") ? "mkv" : "mp4");
        std::string skip;
        const Bytes recording = Crashed(extension, {{"libsvtav1", 5.0}, {"pcm_s16le", 5.0}, {"aac", 5.0}}, &skip);
        if (!skip.empty())
            GTEST_SKIP() << skip;
        ASSERT_FALSE(recording.empty());

        int reads = 0;
        int failAt = -1;
        bool failWithoutError = false;
        const ce::media::StagingReadFn read = [&](HANDLE file, void* buffer, DWORD size, DWORD* got) {
            if (reads++ == failAt) {
                *got = 0;
                SetLastError(ERROR_NETNAME_DELETED);
                return failWithoutError;
            }
            return ReadFile(file, buffer, size, got, nullptr) != FALSE;
        };
        const RecoveryReport whole =
            ce::media::RecoverInterruptedRecording(Save(recording, extension), nullptr, SpoolDirectory(), read);
        ASSERT_EQ(whole.outcome, RecoveryOutcome::kRecovered) << whole.detail;
        const int readsOfARepair = reads;
        ASSERT_GE(readsOfARepair, 4) << "both passes read the file in several pieces";
        std::filesystem::remove(whole.output);

        for (const bool silent : {false, true}) {
            failWithoutError = silent;
            for (failAt = 0; failAt < readsOfARepair; ++failAt) {
                SCOPED_TRACE("read " + std::to_string(failAt) + " of " + std::to_string(readsOfARepair) +
                             (silent ? " comes back empty" : " fails"));
                reads = 0;
                const std::filesystem::path staging = Save(recording, extension);
                const RecoveryReport report =
                    ce::media::RecoverInterruptedRecording(staging, nullptr, SpoolDirectory(), read);
                EXPECT_EQ(report.outcome, RecoveryOutcome::kFailed);
                EXPECT_NE(report.detail.find("read error"), std::string::npos) << report.detail;
                EXPECT_FALSE(ce::media::RecoveryIsTerminal(report.outcome)) << "the next start has to try again";
                ASSERT_TRUE(std::filesystem::exists(staging));
                EXPECT_EQ(ReadBytes(staging), recording);
                EXPECT_TRUE(FilesNamed(L"capture_recovered").empty());
            }
        }
        failAt = -1;
        const RecoveryReport retried = ce::media::RecoverInterruptedRecording(
            directory_ / (std::wstring(L"capture_stage_1_p1_s1.") + extension), nullptr, SpoolDirectory(), read);
        ASSERT_EQ(retried.outcome, RecoveryOutcome::kRecovered) << retried.detail;
        EXPECT_EQ(retried.endUs, whole.endUs);
        std::filesystem::remove(retried.output);
    }
}

TEST_F(RecordingRecoveryFailureTest, ARecordingWithoutACommonEndIsKeptNotDeleted) {
    // One audio track ended before the first video frame did; the three seconds of video are still worth keeping.
    std::string skip;
    const Bytes recording = Crashed(L"mkv", {{"libsvtav1", 3.0}, {"pcm_s16le", 0.03}}, &skip);
    if (!skip.empty())
        GTEST_SKIP() << skip;
    ASSERT_FALSE(recording.empty());
    const std::filesystem::path staging = Save(recording, L"mkv");
    const RecoveryReport report = ce::media::RecoverInterruptedRecording(staging, nullptr, SpoolDirectory());
    ASSERT_EQ(report.outcome, RecoveryOutcome::kKeptIncomplete) << report.detail;
    EXPECT_EQ(report.output.filename().wstring().rfind(L"capture_incomplete_", 0), 0u);
    EXPECT_EQ(ReadBytes(report.output), recording);
}

TEST_F(RecordingRecoveryFailureTest, OnlyAHeaderIsEmptyButAnUnreadableRestIsKept) {
    std::string skip;
    Bytes recording = Crashed(L"mp4", {{"aac", 2.0}}, &skip);
    if (!skip.empty())
        GTEST_SKIP() << skip;
    const std::vector<Box> boxes = TopLevelBoxes(recording);
    const auto fragment = std::find_if(boxes.begin(), boxes.end(), [](const Box& box) { return box.type == "moof"; });
    ASSERT_NE(fragment, boxes.end());
    recording.resize(static_cast<size_t>(fragment->offset));
    const RecoveryReport empty =
        ce::media::RecoverInterruptedRecording(Save(recording, L"mp4"), nullptr, SpoolDirectory());
    EXPECT_EQ(empty.outcome, RecoveryOutcome::kDiscardedEmpty) << empty.detail;

    const uint32_t restBytes = 3 * 1024 * 1024;
    const size_t rest = recording.size();
    recording.resize(rest + restBytes, 0xEE);
    AV_WB32(recording.data() + rest, restBytes);
    std::memcpy(recording.data() + rest + 4, "mdat", 4);
    const RecoveryReport kept =
        ce::media::RecoverInterruptedRecording(Save(recording, L"mp4"), nullptr, SpoolDirectory());
    ASSERT_EQ(kept.outcome, RecoveryOutcome::kKeptIncomplete) << kept.detail;
    EXPECT_EQ(ReadBytes(kept.output), recording);
}

// The records in front of the damage are the recording. They used to be written into the empty staging file, which was
// then deleted as empty together with the spool.
TEST_F(RecordingRecoveryFailureTest, ADamagedSpoolStillGivesBackWhatIsInFrontOfTheDamage) {
    std::string skip;
    const Bytes recording = Crashed(L"mkv", {{"libsvtav1", 4.0}, {"pcm_s16le", 4.0}}, &skip);
    if (!skip.empty())
        GTEST_SKIP() << skip;
    ASSERT_GT(recording.size(), 200000u);
    const Bytes brokenRecord(40, 0xEE);
    for (const size_t onTarget : {size_t{0}, recording.size() / 3}) {
        SCOPED_TRACE(std::to_string(onTarget) + " bytes reached the target");
        const std::filesystem::path staging =
            Save(Bytes(recording.begin(), recording.begin() + static_cast<ptrdiff_t>(onTarget)), L"mkv");
        const std::filesystem::path spool = WriteSpool(
            staging, onTarget, Bytes(recording.begin() + static_cast<ptrdiff_t>(onTarget), recording.end()),
            brokenRecord);
        const RecoveryReport report = ce::media::RecoverInterruptedRecording(staging, nullptr, SpoolDirectory());
        ASSERT_EQ(report.outcome, RecoveryOutcome::kRecovered) << report.detail;
        EXPECT_GT(report.endUs, 2000000);
        EXPECT_EQ(report.detail, "");
        EXPECT_TRUE(std::filesystem::exists(report.output));
        EXPECT_TRUE(std::filesystem::exists(spool)) << "what follows the damage exists nowhere else";
        std::filesystem::remove(report.output);
        std::filesystem::remove(spool);
    }
}

TEST_F(RecordingRecoveryFailureTest, ADamagedSpoolWithoutAReadableRecordDeletesNothing) {
    const std::filesystem::path staging = Save({}, L"mkv");
    const std::filesystem::path spool = WriteSpool(staging, 0, {}, Bytes(4096, 0xEE));
    const RecoveryReport report = ce::media::RecoverInterruptedRecording(staging, nullptr, SpoolDirectory());
    EXPECT_EQ(report.outcome, RecoveryOutcome::kFailed);
    EXPECT_TRUE(std::filesystem::exists(staging));
    EXPECT_TRUE(std::filesystem::exists(spool));
}

TEST_F(RecordingRecoveryFailureTest, ASpoolThatCannotBeReadNowIsTriedAgain) {
    std::string skip;
    const Bytes recording = Crashed(L"mkv", {{"pcm_s16le", 3.0}}, &skip);
    if (!skip.empty())
        GTEST_SKIP() << skip;
    for (const bool targetGone : {false, true}) {
        SCOPED_TRACE(targetGone ? "the staging file is gone" : "the staging file is empty");
        const std::filesystem::path staging = Save({}, L"mkv");
        const std::filesystem::path spool = WriteSpool(staging, 0, recording, {});
        if (targetGone)
            std::filesystem::remove(staging);
        HANDLE blocker = CreateFileW(spool.c_str(), GENERIC_READ | GENERIC_WRITE,
                                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                     FILE_ATTRIBUTE_NORMAL, nullptr);
        ASSERT_NE(blocker, INVALID_HANDLE_VALUE);
        ASSERT_TRUE(LockFile(blocker, 0, 0, 0xFFFFFFFFu, 0xFFFFFFFFu));
        const RecoveryReport blocked = ce::media::RecoverInterruptedRecording(staging, nullptr, SpoolDirectory());
        UnlockFile(blocker, 0, 0, 0xFFFFFFFFu, 0xFFFFFFFFu);
        CloseHandle(blocker);
        EXPECT_EQ(blocked.outcome, RecoveryOutcome::kFailed) << blocked.detail;
        ASSERT_TRUE(std::filesystem::exists(spool));

        const RecoveryReport report = ce::media::RecoverInterruptedRecording(staging, nullptr, SpoolDirectory());
        ASSERT_EQ(report.outcome, RecoveryOutcome::kRecovered) << report.detail;
        EXPECT_GT(report.endUs, 2000000);
        std::filesystem::remove(report.output);
    }
}

// A staging file that is gone but whose spool holds the whole recording is recreated and repaired. That repair can
// run for minutes, and it announces its commencement like any other: the journal walk used to see no file and say
// nothing for the whole repair.
TEST_F(RecordingRecoveryFailureTest, ASpoolOnlyRepairSignalsItsCommencement) {
    std::string skip;
    const Bytes recording = Crashed(L"mkv", {{"pcm_s16le", 3.0}}, &skip);
    if (!skip.empty())
        GTEST_SKIP() << skip;
    ASSERT_FALSE(recording.empty());
    const std::filesystem::path staging = Save({}, L"mkv");
    std::filesystem::remove(staging);  // the staging file is gone; only the spool holds the recording
    WriteSpool(staging, 0, recording, {});
    int announced = 0;
    const RecoveryReport report =
        ce::media::RecoverInterruptedRecording(staging, nullptr, SpoolDirectory(), {}, [&] { ++announced; });
    ASSERT_EQ(report.outcome, RecoveryOutcome::kRecovered) << report.detail;
    EXPECT_EQ(announced, 1);
    std::filesystem::remove(report.output);
}

// The commencement signal precedes the spool's own writes: a replay whose copy runs for minutes announces before
// the first byte reaches the destination, not after it - and exactly once, though both the replay and the repair
// behind it could signal.
TEST_F(RecordingRecoveryFailureTest, ASpoolReplaySignalsCommencementBeforeItsWritesReachTheTarget) {
    std::string skip;
    const Bytes recording = Crashed(L"mkv", {{"pcm_s16le", 3.0}}, &skip);
    if (!skip.empty())
        GTEST_SKIP() << skip;
    ASSERT_FALSE(recording.empty());
    const std::filesystem::path staging = Save({}, L"mkv");
    std::filesystem::remove(staging);  // the staging file is gone; only the spool holds the recording
    WriteSpool(staging, 0, recording, {});
    uintmax_t sizeAtSignal = std::numeric_limits<uintmax_t>::max();
    int announced = 0;
    const RecoveryReport report = ce::media::RecoverInterruptedRecording(
        staging, nullptr, SpoolDirectory(), {},
        [&] {
            ++announced;
            std::error_code ec;
            const uintmax_t size = std::filesystem::file_size(staging, ec);
            sizeAtSignal = ec ? 0 : size;  // not created yet counts as empty
        });
    ASSERT_EQ(report.outcome, RecoveryOutcome::kRecovered) << report.detail;
    EXPECT_EQ(announced, 1);
    EXPECT_EQ(sizeAtSignal, 0u)
        << "the signal precedes the spool's writes: nothing of the recording is in the target yet";
    std::filesystem::remove(report.output);
}

// Whether there is a spool could not be found out, and that was taken for "there is none": the only copy of the
// recording was deleted, or the part of it that was on the local drive was left out. A folder in the spool's place
// refuses to be opened like a file whose drive does not answer.
TEST_F(RecordingRecoveryFailureTest, ASpoolNobodyCanAskAboutIsNotTakenForNone) {
    std::string skip;
    const Bytes recording = Crashed(L"mkv", {{"pcm_s16le", 3.0}}, &skip);
    if (!skip.empty())
        GTEST_SKIP() << skip;
    for (const bool targetGone : {false, true}) {
        SCOPED_TRACE(targetGone ? "the staging file is gone" : "the staging file has the beginning");
        const std::filesystem::path staging = Save(targetGone ? Bytes{} : recording, L"mkv");
        if (targetGone)
            std::filesystem::remove(staging);
        const std::filesystem::path spool = ce::mux::SpoolPathForStaging(staging, SpoolDirectory());
        std::filesystem::create_directories(spool);
        const RecoveryReport blocked = ce::media::RecoverInterruptedRecording(staging, nullptr, SpoolDirectory());
        EXPECT_EQ(blocked.outcome, RecoveryOutcome::kFailed) << blocked.detail;
        EXPECT_FALSE(ce::media::RecoveryIsTerminal(blocked.outcome)) << "asked again at the next start";
        EXPECT_EQ(std::filesystem::exists(staging), !targetGone);

        std::filesystem::remove(spool);
        ASSERT_EQ(WriteSpool(staging, 0, recording, {}), spool);
        const RecoveryReport report = ce::media::RecoverInterruptedRecording(staging, nullptr, SpoolDirectory());
        ASSERT_EQ(report.outcome, RecoveryOutcome::kRecovered) << report.detail;
        EXPECT_GT(report.endUs, 2000000);
        std::filesystem::remove(report.output);
    }
}

// FFmpeg says "end of file" to a fragment it cannot parse, with the rest of the recording behind it.
TEST_F(RecordingRecoveryFailureTest, ADamagedRecordingIsRepairedUpToTheDamageAndKept) {
    std::string skip;
    Bytes recording = Crashed(L"mp4", {{"libsvtav1", 6.0}, {"aac", 6.0}}, &skip);
    if (!skip.empty())
        GTEST_SKIP() << skip;
    std::vector<uint64_t> fragments;
    for (const Box& box : TopLevelBoxes(recording)) {
        if (box.type == "moof")
            fragments.push_back(box.offset);
    }
    ASSERT_GE(fragments.size(), 4u);
    AV_WB32(recording.data() + fragments[2], 3);  // no box is that small

    const std::filesystem::path staging = Save(recording, L"mp4");
    const RecoveryReport report = ce::media::RecoverInterruptedRecording(staging, nullptr, SpoolDirectory());
    ASSERT_EQ(report.outcome, RecoveryOutcome::kRecovered) << report.detail;
    EXPECT_GT(report.endUs, 300000);
    EXPECT_LT(report.endUs, 5000000);
    EXPECT_EQ(report.detail, "damaged");
    EXPECT_FALSE(std::filesystem::exists(staging));
    const std::vector<std::filesystem::path> kept = FilesNamed(L"capture_incomplete_");
    ASSERT_EQ(kept.size(), 1u);
    EXPECT_EQ(ReadBytes(kept.front()), recording);
}

}  // namespace
