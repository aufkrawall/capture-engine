// Who may end a screenshot request, and when the next one may be posted (common/ipc/shared_defs_detail/screenshot_request.h).
// The steps of a cancellation are taken one by one, with the controller acting in between.

#include <gtest/gtest.h>

#include <memory>

#include "common/ipc/shared_defs.h"

namespace {

constexpr uint32_t kGame = 100;
constexpr uint32_t kOther = 200;

class ScreenshotRequestProtocolTest : public ::testing::Test {
protected:
    bool Post(uint64_t request, const char* event = "event") {
        return state_.PostScreenshotRequest(request, kGame, "path", event);
    }
    ScreenshotRequestStatus Status() const {
        return static_cast<ScreenshotRequestStatus>(state_.screenshotStatus.load());
    }
    // The controller's wait is over without a picture.
    bool GiveUp(uint64_t request) {
        if (!state_.TakeBackScreenshotRequest(request))
            return false;
        state_.ClearTakenScreenshotRequest();
        return true;
    }

    const std::unique_ptr<CaptureState> owned_ = std::make_unique<CaptureState>();
    CaptureState& state_ = *owned_;
};

}  // namespace

// The controller's wait ran out while the cancellation was under way. It reset the request and posted the next one, whose
// id and status the cancellation then overwrote: no hook answered it, nor any later one.
TEST_F(ScreenshotRequestProtocolTest, NoRequestFollowsUntilACancellationIsWritten) {
    ASSERT_TRUE(Post(1, "first"));
    ASSERT_EQ(state_.BeginScreenshotCancellation(kOther, 0), 1u);
    EXPECT_TRUE(state_.ScreenshotRequestInProgress());
    EXPECT_EQ(state_.ScreenshotRequestFor(kGame), 0u);
    EXPECT_FALSE(state_.ClaimScreenshotRequest(kGame, 1));

    EXPECT_FALSE(GiveUp(1)) << "it is the canceller's to end";
    EXPECT_FALSE(Post(2, "second"));

    char event[32]{};
    state_.FinishScreenshotCancellation(1, event, sizeof(event));
    EXPECT_STREQ(event, "first");
    EXPECT_EQ(Status(), ScreenshotRequestStatus::Failed);
    EXPECT_EQ(state_.screenshotCompletedRequestId.load(), 1u);
    EXPECT_EQ(state_.screenshotError.load(), 1223u);
    EXPECT_FALSE(state_.ScreenshotRequestInProgress());

    ASSERT_TRUE(Post(2, "second"));
    EXPECT_EQ(state_.ScreenshotRequestFor(kGame), 2u);
    EXPECT_TRUE(state_.ClaimScreenshotRequest(kGame, 2));
}

TEST_F(ScreenshotRequestProtocolTest, ACancellationThatComesTooLateChangesNothing) {
    ASSERT_TRUE(Post(1));
    ASSERT_TRUE(GiveUp(1));
    EXPECT_EQ(state_.BeginScreenshotCancellation(kOther, 0), 0u);
    EXPECT_EQ(Status(), ScreenshotRequestStatus::Idle);

    ASSERT_TRUE(Post(2));
    char event[32]{};
    state_.FinishScreenshotCancellation(0, event, sizeof(event));  // it ended nothing
    EXPECT_STREQ(event, "");
    EXPECT_FALSE(GiveUp(1)) << "nor does the controller end a newer request for an older one";
    EXPECT_EQ(state_.ScreenshotRequestFor(kGame), 2u);
}

// The canceller has taken the status, and the controller ends the request before the canceller gets to the id.
TEST_F(ScreenshotRequestProtocolTest, TheControllerCanEndARequestWhoseStatusIsTaken) {
    ASSERT_TRUE(Post(1));
    state_.screenshotStatus.store(static_cast<uint32_t>(ScreenshotRequestStatus::Cancelling));
    ASSERT_TRUE(GiveUp(1));
    EXPECT_EQ(Status(), ScreenshotRequestStatus::Idle);
    ASSERT_TRUE(Post(2));
    EXPECT_EQ(state_.ScreenshotRequestFor(kGame), 2u);
}

TEST_F(ScreenshotRequestProtocolTest, OnlyAPendingRequestOfAnotherGameIsCancelled) {
    EXPECT_FALSE(state_.CancelPendingScreenshotIfNotFor(kOther, 0)) << "there is none";
    ASSERT_TRUE(Post(1));
    EXPECT_FALSE(state_.CancelPendingScreenshotIfNotFor(kGame, 7));
    ASSERT_TRUE(state_.ClaimScreenshotRequest(kGame, 1));
    EXPECT_FALSE(state_.CancelPendingScreenshotIfNotFor(kOther, 0)) << "it is being answered";
    EXPECT_EQ(Status(), ScreenshotRequestStatus::Writing);
    EXPECT_EQ(state_.screenshotRequestId.load(), 1u);
}
