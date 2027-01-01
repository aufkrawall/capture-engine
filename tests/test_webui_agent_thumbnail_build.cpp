// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// A thumbnail that takes longer than one answer waits for (frontend/agent/agent_thumbnail_build.h).
//
// The agent answers one request at a time. While pictures were built on that same thread, one slow file made the tray
// give the whole agent up, and every page action that needs it was refused until it was running again.
#include "frontend/agent/agent_thumbnail.h"

#include <gtest/gtest.h>

#include <windows.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <future>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "frontend/agent/agent_paths.h"
#include "tests/hang_limit.h"
#include "tests/running_test_folder.h"

namespace {

using ce::frontend::agent::AgentCodecError;
using ce::frontend::agent::AgentDirection;
using ce::frontend::agent::AgentFrame;
using ce::frontend::agent::AgentOp;
using ce::frontend::agent::AgentRefusalCode;
using ce::frontend::agent::AgentRefusalCodeOf;
using ce::frontend::agent::AgentStatus;
using ce::frontend::agent::AgentThumbnail;
using ce::frontend::agent::AgentThumbnailOptions;
using ce::frontend::agent::kMaxThumbnailBuilds;
using ce::frontend::agent::kMaxThumbnailImageBytes;
using ce::frontend::agent::ThumbnailBuilder;
using ce::frontend::agent::ThumbnailBuildResult;
using ce::frontend::agent::ThumbnailImage;
using ce::frontend::agent::ThumbnailJob;

bool WriteBytes(const std::filesystem::path& path, std::string_view bytes) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    DWORD written = 0;
    const BOOL ok = WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
    CloseHandle(file);
    return ok != FALSE && written == bytes.size();
}

// The start of a 320x180 JPEG, up to its frame header. A build that finishes between two requests is answered from the
// cache, which reads the size back: bytes without a header are no picture there, and the file would be built again.
constexpr std::string_view kPicture(
    "\xFF\xD8\xFF\xC0\x00\x11\x08\x00\xB4\x01\x40\x03\x01\x22\x00\x02\x11\x01\x03\x11\x01", 21);

AgentFrame Request(const std::filesystem::path& path) {
    AgentFrame frame;
    frame.request_id = 41;
    frame.op = AgentOp::Thumbnail;
    frame.fields = {320, 0, 0};
    std::string wire;
    ce::frontend::agent::WideToUtf8(path.wstring(), wire);
    frame.strings = {wire};
    return frame;
}
// A producer that is stuck on one file, as a sleeping drive or a shell extension is, until the test lets it go.
struct StuckProducer {
    std::promise<void> release;
    std::shared_future<void> released{release.get_future()};
    std::atomic<int> calls{0};
    bool let_go = false;

    void Release() {
        if (!std::exchange(let_go, true))
            release.set_value();
    }
    ce::frontend::agent::ThumbnailProducer Shell(std::wstring stuck_name, bool answers) {
        return [this, stuck_name = std::move(stuck_name), answers](const std::wstring& path, uint32_t, uint32_t,
                                                                   ThumbnailImage& out, std::string& why) {
            ++calls;
            if (path.find(stuck_name) != std::wstring::npos)
                released.wait();
            if (!answers) {
                why = "scripted: none";
                return false;
            }
            out.width = 320;
            out.height = 180;
            out.pixels.assign(static_cast<size_t>(out.width) * out.height * 4, 0xFF);
            return true;
        };
    }
};

// The body waits for its builds when it ends. Declared after it, this lets them go first, also when an assertion ended the
// test early.
struct ReleaseAtExit {
    StuckProducer& stuck;
    ~ReleaseAtExit() {
        stuck.Release();
    }
};

void ExpectStillWorking(const AgentFrame& reply) {
    EXPECT_EQ(reply.status, AgentStatus::Refused);
    EXPECT_EQ(AgentRefusalCodeOf(reply), AgentRefusalCode::StillWorking);
    std::string bytes;
    AgentCodecError error = AgentCodecError::None;
    EXPECT_TRUE(EncodeAgentFrame(reply, AgentDirection::Response, bytes, error));
}

class ThumbnailBuildTest : public ::testing::Test {
protected:
    void SetUp() override {
        base_ = ce::test_support::RunningTestFolder("agent_thumbnail_build");
        std::error_code ignored;
        std::filesystem::remove_all(base_, ignored);
        ASSERT_TRUE(std::filesystem::create_directories(base_ / "cache"));
        clip_ = base_ / "clip.mp4";
        ASSERT_TRUE(WriteBytes(clip_, "never read: the producer is scripted"));
        options_.cache_root = (base_ / "cache").wstring();
        options_.answer_wait = std::chrono::milliseconds(1);
        options_.encode = Encoder();
        ce::frontend::agent::AgentPathRefusal refusal = ce::frontend::agent::AgentPathRefusal::None;
        ASSERT_TRUE(options_.roots.Add(base_.wstring(), refusal));
    }
    void TearDown() override {
        std::error_code ignored;
        std::filesystem::remove_all(base_, ignored);
    }

    ce::frontend::agent::ThumbnailEncoder Encoder() {
        return [this](const ThumbnailImage&, bool, const std::wstring& path, uint64_t& bytes, std::string&) {
            ++encoded_;
            bytes = kPicture.size();
            return WriteBytes(path, kPicture);
        };
    }
    // Asks until the build that is running has been collected.
    AgentFrame Collect(AgentThumbnail& body) {
        return AskWhile(body, Request(clip_), AgentRefusalCode::StillWorking);
    }
    // Repeats the request while it is refused with `code`. An answer that never changes fails the test instead of
    // hanging it.
    static AgentFrame AskWhile(AgentThumbnail& body, const AgentFrame& request, AgentRefusalCode code) {
        const auto limit = std::chrono::steady_clock::now() + ce::test_support::kHangLimit;
        AgentFrame reply = body.Thumbnail(request);
        while (AgentRefusalCodeOf(reply) == code) {
            if (std::chrono::steady_clock::now() >= limit) {
                ADD_FAILURE() << "still refused with code " << static_cast<int>(code);
                break;
            }
            std::this_thread::yield();
            reply = body.Thumbnail(request);
        }
        return reply;
    }

    std::filesystem::path base_;
    std::filesystem::path clip_;
    AgentThumbnailOptions options_;
    std::atomic<int> encoded_{0};
};

TEST_F(ThumbnailBuildTest, ASlowPictureCostsNoAnswerAndIsCollectedLater) {
    StuckProducer stuck;
    options_.shell = stuck.Shell(L"clip.mp4", true);
    AgentThumbnail body(options_);
    const ReleaseAtExit release{stuck};
    ExpectStillWorking(body.Thumbnail(Request(clip_)));
    ExpectStillWorking(body.Thumbnail(Request(clip_)));
    stuck.Release();
    const AgentFrame reply = Collect(body);
    EXPECT_EQ(reply.status, AgentStatus::Ok);
    ASSERT_EQ(reply.fields.size(), 3u);
    EXPECT_EQ(reply.fields[0], 320);
    EXPECT_EQ(reply.fields[1], 180);
    EXPECT_EQ(reply.fields[2], static_cast<int64_t>(kPicture.size()));
    EXPECT_EQ(stuck.calls, 1) << "later questions wait for the build of the first";
    EXPECT_EQ(encoded_, 1);
}

TEST_F(ThumbnailBuildTest, ASlowFileWithoutAPictureIsRemembered) {
    // The request that started the build is long answered when it finds nothing; the file must not be tried again.
    StuckProducer stuck;
    options_.shell = stuck.Shell(L"clip.mp4", false);
    AgentThumbnail body(options_);
    const ReleaseAtExit release{stuck};
    ExpectStillWorking(body.Thumbnail(Request(clip_)));
    stuck.Release();
    EXPECT_EQ(Collect(body).status, AgentStatus::Refused);
    const AgentFrame again = body.Thumbnail(Request(clip_));
    EXPECT_EQ(again.status, AgentStatus::Refused);
    EXPECT_EQ(AgentRefusalCodeOf(again), AgentRefusalCode::None);
    EXPECT_EQ(stuck.calls, 1);
}

TEST_F(ThumbnailBuildTest, ARefreshThatFoundNoFreeSlotSaysThatNothingHasBegun) {
    StuckProducer stuck;
    options_.shell = stuck.Shell(L"stuck", false);
    AgentThumbnail body(options_);
    const ReleaseAtExit release{stuck};
    AgentFrame refresh = Request(clip_);
    refresh.fields.push_back(1);
    ASSERT_EQ(AgentRefusalCodeOf(Collect(body)), AgentRefusalCode::None) << "remembered as a file without a picture";
    ASSERT_EQ(stuck.calls, 1);

    for (size_t slot = 0; slot < kMaxThumbnailBuilds; ++slot) {
        const std::filesystem::path slow = base_ / ("stuck" + std::to_string(slot) + ".mp4");
        ASSERT_TRUE(WriteBytes(slow, "never read"));
        ExpectStillWorking(body.Thumbnail(Request(slow)));
    }
    const AgentFrame busy = body.Thumbnail(refresh);
    EXPECT_EQ(busy.status, AgentStatus::Refused);
    EXPECT_EQ(AgentRefusalCodeOf(busy), AgentRefusalCode::NotStarted);
    std::string bytes;
    AgentCodecError error = AgentCodecError::None;
    EXPECT_TRUE(EncodeAgentFrame(busy, AgentDirection::Response, bytes, error));

    stuck.Release();
    AgentFrame reply = AskWhile(body, refresh, AgentRefusalCode::NotStarted);
    if (AgentRefusalCodeOf(reply) == AgentRefusalCode::StillWorking)
        reply = Collect(body);
    EXPECT_EQ(AgentRefusalCodeOf(reply), AgentRefusalCode::None);
    EXPECT_EQ(stuck.calls, static_cast<int>(kMaxThumbnailBuilds) + 2) << "the file was looked at again";
}

TEST_F(ThumbnailBuildTest, OneSlowFileDoesNotHoldUpAnother) {
    StuckProducer stuck;
    ThumbnailBuilder builder(stuck.Shell(L"stuck", true), {}, Encoder());
    const ReleaseAtExit release{stuck};
    const auto job = [this](const std::wstring& name, uint64_t index) {
        ThumbnailJob result;
        result.key.file_index = index;
        result.key.box_width = 320;
        result.key.box_height = 320;
        result.file = name;
        result.png_path = (base_ / (name + L".png")).wstring();
        result.jpeg_path = (base_ / (name + L".jpeg")).wstring();
        return result;
    };
    constexpr std::chrono::milliseconds kShort{1};
    EXPECT_FALSE(builder.Build(job(L"stuck1", 1), kShort).has_value());
    const auto other = builder.Build(job(L"other", 2), ce::test_support::kHangLimit);
    if (!other)
        FAIL() << "the second thumbnail did not finish";
    EXPECT_EQ(other->result, ThumbnailBuildResult::Written);
    // Slow files take the slots one by one and no more than there are; then every file waits.
    for (uint64_t index = 3; index < 2 + kMaxThumbnailBuilds; ++index)
        EXPECT_FALSE(builder.Build(job(L"stuck" + std::to_wstring(index), index), kShort).has_value());
    EXPECT_FALSE(builder.Build(job(L"late", 90), kShort).has_value());
    EXPECT_FALSE(builder.Building(job(L"late", 90).key));
    stuck.Release();
    std::vector<uint64_t> slow = {1};
    for (uint64_t index = 3; index < 2 + kMaxThumbnailBuilds; ++index)
        slow.push_back(index);
    for (const uint64_t index : slow) {
        // Collects the one that is running, as soon as it says it is done.
        const auto done = builder.Build(job(L"stuck" + std::to_wstring(index), index), ce::test_support::kHangLimit);
        ASSERT_TRUE(done.has_value()) << "slow thumbnail " << index << " did not finish";
    }
    const auto late = builder.Build(job(L"late", 90), ce::test_support::kHangLimit);
    if (!late)
        FAIL() << "the queued thumbnail did not finish";
    EXPECT_EQ(late->result, ThumbnailBuildResult::Written);
    EXPECT_EQ(stuck.calls, static_cast<int>(kMaxThumbnailBuilds) + 2) << "a file without a slot was not started";
}

// An encoder that writes past the 8 MiB bound: a detailed shell thumbnail with transparency encodes to a PNG that
// large. The build fails, and the file it wrote must be gone before the failure is returned - the cache accounts
// only what it commits, so an orphaned picture would grow the folder past its cap until a later sweep ran.
TEST_F(ThumbnailBuildTest, AnOversizedPictureIsRemovedBeforeTheFailureIsReturned) {
    const auto shell = [](const std::wstring&, uint32_t, uint32_t, ThumbnailImage& out, std::string&) {
        out.width = 320;
        out.height = 180;
        out.pixels.assign(static_cast<size_t>(out.width) * out.height * 4, 0xFF);
        out.pixels[3] = 0x00;  // one pixel lets the background through, which only PNG keeps
        return true;
    };
    const auto oversized = [this](const ThumbnailImage&, bool, const std::wstring& path, uint64_t& bytes,
                                 std::string&) {
        ++encoded_;
        bytes = kMaxThumbnailImageBytes + 1;
        return WriteBytes(path, std::string(static_cast<size_t>(bytes), '\x42'));
    };
    ThumbnailBuilder builder(shell, {}, oversized);
    ThumbnailJob job;
    job.key.box_width = 320;
    job.key.box_height = 180;
    job.file = clip_.wstring();
    job.png_path = (base_ / "cache" / "oversized.png").wstring();
    job.jpeg_path = (base_ / "cache" / "oversized.jpeg").wstring();
    const auto build = builder.Build(job, ce::test_support::kHangLimit);
    ASSERT_TRUE(build.has_value()) << "the oversized thumbnail did not finish";
    EXPECT_EQ(build->result, ThumbnailBuildResult::EncodeFailed);
    EXPECT_TRUE(build->png) << "a picture with transparency is a PNG";
    EXPECT_EQ(encoded_, 1);
    // The failure is returned with no file left behind: nothing unaccounted stays in the cache folder.
    std::error_code ignored;
    EXPECT_FALSE(std::filesystem::exists(job.png_path, ignored)) << "the oversized output was left behind";
    EXPECT_TRUE(std::filesystem::is_empty(base_ / "cache", ignored));
}

}  // namespace
