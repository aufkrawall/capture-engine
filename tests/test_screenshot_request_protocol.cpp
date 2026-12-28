// Who may end a screenshot request, and what one that comes too late can do to the next (screenshot_request.h). Every step is
// one atomic exchange, so each order in which the participants can meet is a sequence of calls.

#include <gtest/gtest.h>

#include <functional>
#include <memory>
#include <utility>
#include <vector>

#include "common/ipc/shared_defs.h"

namespace {

constexpr uint32_t kGame = 100;
constexpr uint32_t kOther = 200;
using Status = ScreenshotRequestStatus;

class ScreenshotRequestProtocolTest : public ::testing::Test {
protected:
    bool Post(uint64_t request, const char* event = "event") {
        return state_.PostScreenshotRequest(request, kGame, "path", event);
    }
    bool Finish(uint64_t request, Status status, uint32_t error = 0) {
        return state_.FinishScreenshotRequest(
            request, status, error,
            status == Status::Succeeded ? ScreenshotPayloadKind::RawV2 : ScreenshotPayloadKind::None);
    }
    void ExpectState(uint64_t request, Status status) {
        EXPECT_EQ(state_.ScreenshotRequest().id, request);
        EXPECT_EQ(state_.ScreenshotRequest().status, status);
    }

    const std::unique_ptr<CaptureState> owned_ = std::make_unique<CaptureState>();
    CaptureState& state_ = *owned_;
};

}  // namespace

TEST_F(ScreenshotRequestProtocolTest, NumberStatusAndResultAreReadTogether) {
    EXPECT_FALSE(Post(ce::screenshot_request::kMaxId + 1));
    ASSERT_TRUE(Post(ce::screenshot_request::kMaxId));
    ASSERT_TRUE(state_.ClaimScreenshotRequest(kGame, ce::screenshot_request::kMaxId));
    ASSERT_TRUE(state_.FinishScreenshotRequest(ce::screenshot_request::kMaxId, Status::Failed, 0xFFFFFFFFu,
                                               ScreenshotPayloadKind::RawV2));
    const ScreenshotRequestState result = state_.TakeScreenshotResult(ce::screenshot_request::kMaxId);
    EXPECT_EQ(result.id, ce::screenshot_request::kMaxId);
    EXPECT_EQ(result.status, Status::Failed);
    EXPECT_EQ(result.payload, ScreenshotPayloadKind::RawV2);
    EXPECT_EQ(result.error, 0xFFFFFFFFu);
    ExpectState(0, Status::Idle);
}

// Each of them checked the number and then wrote. Held up in between, it wrote over the request posted since.
TEST_F(ScreenshotRequestProtocolTest, WhoeverComesTooLateLeavesTheNextRequestAlone) {
    const std::vector<std::pair<const char*, std::function<bool()>>> late = {
        {"succeeds", [&] { return Finish(1, Status::Succeeded); }},
        {"fails", [&] { return Finish(1, Status::Failed, 5); }},
        {"refuses", [&] { return state_.RefuseScreenshotRequest(1, Status::Busy, 170); }},
        {"claims", [&] { return state_.ClaimScreenshotRequest(kGame, 1); }},
        {"gives up", [&] { return state_.TakeScreenshotResult(1).id != 0; }},
    };
    for (const auto& [name, act] : late) {
        for (const bool answering : {false, true}) {
            SCOPED_TRACE(name);
            SCOPED_TRACE(answering);
            ASSERT_TRUE(Post(1));
            ASSERT_EQ(state_.ScreenshotRequestFor(kGame), 1u);  // seen by the one that is held up
            ASSERT_TRUE(state_.CancelPendingScreenshotIfNotFor(kOther, 0));
            EXPECT_EQ(state_.TakeScreenshotResult(1).error, 1223u);
            ASSERT_TRUE(Post(2));
            if (answering)
                ASSERT_TRUE(state_.ClaimScreenshotRequest(kGame, 2));
            EXPECT_FALSE(act());
            ExpectState(2, answering ? Status::Writing : Status::Pending);
            if (!answering)
                ASSERT_TRUE(state_.ClaimScreenshotRequest(kGame, 2));
            ASSERT_TRUE(Finish(2, Status::Succeeded));
            EXPECT_EQ(state_.TakeScreenshotResult(2).payload, ScreenshotPayloadKind::RawV2);
        }
    }
}

TEST_F(ScreenshotRequestProtocolTest, TheFirstToEndARequestDecides) {
    ASSERT_TRUE(Post(1));
    ASSERT_TRUE(state_.CancelPendingScreenshotIfNotFor(kOther, 0));
    EXPECT_FALSE(state_.RefuseScreenshotRequest(1, Status::Failed, 5)) << "a hook that could not capture, after the cancellation";
    EXPECT_EQ(state_.ScreenshotRequest().error, 1223u);

    ASSERT_TRUE(Post(2));
    ASSERT_TRUE(state_.RefuseScreenshotRequest(2, Status::Failed, 5));
    EXPECT_FALSE(state_.CancelPendingScreenshotIfNotFor(kOther, 0));
    EXPECT_FALSE(Finish(2, Status::Succeeded));
    EXPECT_EQ(state_.TakeScreenshotResult(2).error, 5u);

    // The wait is over while the picture is being written.
    ASSERT_TRUE(Post(3));
    ASSERT_TRUE(state_.ClaimScreenshotRequest(kGame, 3));
    EXPECT_EQ(state_.TakeScreenshotResult(3).status, Status::Writing);
    EXPECT_FALSE(Finish(3, Status::Succeeded));
    ExpectState(0, Status::Idle);
}

TEST_F(ScreenshotRequestProtocolTest, ANumberOutOfRangeIsNobodysRequest) {
    constexpr uint64_t kAliasOfOne = ce::screenshot_request::kMaxId + 2;
    ASSERT_TRUE(Post(1));
    EXPECT_FALSE(state_.RefuseScreenshotRequest(kAliasOfOne, Status::Failed, 5));
    EXPECT_FALSE(state_.ClaimScreenshotRequest(kGame, kAliasOfOne));
    EXPECT_EQ(state_.TakeScreenshotResult(kAliasOfOne).id, 0u);
    ExpectState(1, Status::Pending);
    ASSERT_TRUE(state_.ClaimScreenshotRequest(kGame, 1));
    EXPECT_FALSE(Finish(kAliasOfOne, Status::Succeeded));
    ExpectState(1, Status::Writing);
}

// Two capture paths of one game saw the request. The one that did not get it reported the other's as busy.
TEST_F(ScreenshotRequestProtocolTest, OnlyTheClaimantEndsAClaimedRequest) {
    ASSERT_TRUE(Post(1));
    EXPECT_FALSE(Finish(1, Status::Succeeded)) << "nobody has claimed it";
    ExpectState(1, Status::Pending);
    ASSERT_TRUE(state_.ClaimScreenshotRequest(kGame, 1));
    for (const Status status : {Status::Busy, Status::Failed})
        EXPECT_FALSE(state_.RefuseScreenshotRequest(1, status, 170));
    ExpectState(1, Status::Writing);
    EXPECT_EQ(state_.ScreenshotRequest().error, 0u);
    ASSERT_TRUE(Finish(1, Status::Succeeded));
    EXPECT_EQ(state_.TakeScreenshotResult(1).payload, ScreenshotPayloadKind::RawV2);
}

TEST_F(ScreenshotRequestProtocolTest, AnEndedGameTakesOnlyAnUnfinishedRequestAlong) {
    char event[32]{};
    ASSERT_TRUE(Post(1, "first"));
    ASSERT_TRUE(state_.ClaimScreenshotRequest(kGame, 1));
    state_.WithdrawScreenshotRequestOf(kOther, event, sizeof(event));
    EXPECT_STREQ(event, "");
    state_.WithdrawScreenshotRequestOf(kGame, event, sizeof(event));
    EXPECT_STREQ(event, "first");
    EXPECT_FALSE(Finish(1, Status::Succeeded));
    EXPECT_EQ(state_.TakeScreenshotResult(1).status, Status::Idle);

    ASSERT_TRUE(Post(2, "second"));
    ASSERT_TRUE(state_.ClaimScreenshotRequest(kGame, 2));
    ASSERT_TRUE(Finish(2, Status::Succeeded));
    state_.WithdrawScreenshotRequestOf(kGame, event, sizeof(event));
    EXPECT_STREQ(event, "second");
    EXPECT_EQ(state_.TakeScreenshotResult(2).status, Status::Succeeded);
}

TEST_F(ScreenshotRequestProtocolTest, OnlyAPendingRequestOfAnotherGameIsCancelled) {
    EXPECT_FALSE(state_.CancelPendingScreenshotIfNotFor(kOther, 0)) << "there is none";
    ASSERT_TRUE(Post(1));
    EXPECT_FALSE(state_.CancelPendingScreenshotIfNotFor(kGame, 7));
    ASSERT_TRUE(state_.ClaimScreenshotRequest(kGame, 1));
    EXPECT_FALSE(state_.CancelPendingScreenshotIfNotFor(kOther, 0)) << "it is being answered";
    ExpectState(1, Status::Writing);
}
