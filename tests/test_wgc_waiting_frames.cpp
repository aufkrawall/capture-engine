// The frames of a screen capture between their delivery and whoever takes them (captureengine/media/wgc_waiting_frames.h),
// with a scripted display and a pool whose slots hold numbers instead of pictures.
#include "captureengine/media/wgc_waiting_frames.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <functional>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#include "common/capture/capture_pipeline_policy.h"

namespace {

using ce::wgc::FrameTake;
using ce::wgc::PlacedFrame;
using ce::wgc::Placement;
using ce::wgc::SlotWrite;

struct TestFrame {
    int id = 0;
    std::atomic<int>* released = nullptr;  // counts what stands for the reference to the texture
    int64_t timestamp = 0;
    int64_t rawTimestamp = 0;
    bool duplicateSourceTimestamp = false;
    uint32_t sourceFrameSpan = 1;
    bool displayUnconfirmed = false;
    WgcPoolSlotLease poolLease;
};

struct ReleaseTestFrame {
    void operator()(TestFrame& frame) const {
        if (frame.released)
            ++*std::exchange(frame.released, nullptr);
    }
};

using Queue = ce::wgc::WaitingFrames<TestFrame, ReleaseTestFrame>;

struct FakeDisplay {
    std::atomic<bool> changed{false};
    std::atomic<bool> confirmed{true};
    mutable std::atomic<int> asked{0};

    bool Changed() const {
        return changed;
    }
    bool Confirmed() const {
        ++asked;
        return confirmed;
    }
};

const auto kAdmit = [](const auto&) { return true; };

class WgcWaitingFramesTest : public ::testing::Test {
protected:
    void UsePool(uint32_t slots) {
        pool_ = std::make_shared<WgcPoolLeaseState>();
        pool_->Init(slots, ++generation_);
        content_.assign(slots, 0);
    }
    // What the capture does with one source frame.
    template <typename Admit>
    PlacedFrame Arrive(int id, Admit&& admit, SlotWrite result = SlotWrite::Written) {
        PlacedFrame placed = ce::wgc::PlaceInPool(queue_, pool_, 0, admit, [&](uint32_t slot, bool) {
            ++writes_;
            if (duringWrite_)
                duringWrite_();
            if (result == SlotWrite::Written)
                content_[slot] = id;
            return result;
        });
        if (placed.outcome == Placement::Placed) {
            TestFrame frame;
            frame.id = id;
            frame.released = &released_;
            frame.timestamp = frame.rawTimestamp = id;
            frame.displayUnconfirmed = !display_.confirmed;
            frame.poolLease = std::move(placed.lease);
            ++queued_;
            queue_.Push(std::move(frame));
        }
        return placed;
    }
    PlacedFrame Arrive(int id, SlotWrite result = SlotWrite::Written) {
        return Arrive(id, kAdmit, result);
    }
    void Take(TestFrame&& frame) {
        EXPECT_EQ(content_[frame.poolLease.Slot()], frame.id) << "its slot still shows it";
        taken_.push_back(frame.id);
        spans_.push_back(frame.sourceFrameSpan);
        ReleaseTestFrame{}(frame);
    }
    // CFR: the recording pulls.
    FrameTake Pull() {
        for (;;) {
            TestFrame frame;
            const FrameTake take = queue_.TakeNext(display_, frame);
            if (take != FrameTake::Taken)
                return take;
            Take(std::move(frame));
        }
    }
    // VFR: the frames are handed over.
    FrameTake Deliver() {
        return queue_.DeliverAll(display_, [this](TestFrame&& frame) { Take(std::move(frame)); });
    }
    void ExpectNothingLeaked() {
        EXPECT_EQ(pool_->leasedCurrent, 0u);
        EXPECT_EQ(pool_->releaseMismatchCount, 0u) << "a slot was given back twice";
        EXPECT_EQ(released_, queued_) << "every texture reference goes back once";
    }

    FakeDisplay display_;
    std::shared_ptr<WgcPoolLeaseState> pool_;
    uint64_t generation_ = 0;
    std::vector<int> content_;
    std::atomic<int> released_{0};
    int queued_ = 0;
    int writes_ = 0;
    std::function<void()> duringWrite_;
    std::vector<int> taken_;
    std::vector<uint32_t> spans_;
    Queue queue_;
};

using Ids = std::vector<int>;

}  // namespace

// Frames that arrived while the display was asked about its colours were thrown away. When the picture then stood still,
// the last one never came again and the recording repeated the one before it.
TEST_F(WgcWaitingFramesTest, TheLastFrameBeforeAStillPictureIsPulledOnceTheDisplayIsConfirmed) {
    UsePool(4);
    display_.confirmed = false;
    Arrive(1);
    EXPECT_EQ(Pull(), FrameTake::AwaitsDisplay);
    EXPECT_TRUE(taken_.empty());
    display_.confirmed = true;  // and no other frame arrives
    EXPECT_EQ(Pull(), FrameTake::Empty);
    EXPECT_EQ(taken_, Ids({1}));
    ExpectNothingLeaked();
}

TEST_F(WgcWaitingFramesTest, TheLastFrameBeforeAStillPictureIsDeliveredOnceTheDisplayIsConfirmed) {
    UsePool(4);
    display_.confirmed = false;
    Arrive(1);
    EXPECT_EQ(Deliver(), FrameTake::AwaitsDisplay);
    EXPECT_TRUE(taken_.empty());
    display_.confirmed = true;
    EXPECT_EQ(Deliver(), FrameTake::Empty);
    EXPECT_EQ(taken_, Ids({1}));
    ExpectNothingLeaked();
}

TEST_F(WgcWaitingFramesTest, AllWaitingFramesComeInOrderAfterOneAnswer) {
    UsePool(8);
    Arrive(1);
    display_.confirmed = false;
    Arrive(2);
    Arrive(3);
    display_.confirmed = true;
    Arrive(4);
    display_.confirmed = false;
    EXPECT_EQ(Pull(), FrameTake::AwaitsDisplay);
    EXPECT_EQ(taken_, Ids({1})) << "nothing overtakes the ones in doubt";
    EXPECT_EQ(display_.asked, 1);
    display_.confirmed = true;
    EXPECT_EQ(Pull(), FrameTake::Empty);
    EXPECT_EQ(taken_, Ids({1, 2, 3, 4}));
    EXPECT_EQ(display_.asked, 2) << "one answer covers all that were waiting";
    ExpectNothingLeaked();
}

// The budget says no to the newer frame, and another slot would not change that. The waiting one was given up for it all
// the same, the second try was refused as well, and both were lost.
TEST_F(WgcWaitingFramesTest, AFrameTheRateRefusesCostsNoWaitingFrame) {
    UsePool(8);
    display_.confirmed = false;
    Arrive(1);
    int judged = 0;
    const auto noCredit = [&](const auto& giveUpWaiting) {
        ++judged;
        const auto decision = ce::capture_policy::DecideWgcIngressAdmission(7, 18, 0, false, 60, 240, 240, 1.0, 5, 2,
                                                                            false, 0.25);
        EXPECT_STREQ(decision.reason, "wgc_ingress_decimated_credit");
        const bool onlySlotsMissing = decision.softReservePressure || decision.hardReservePressure;
        return decision.accept || (onlySlotsMissing && giveUpWaiting());
    };
    EXPECT_EQ(Arrive(2, noCredit).outcome, Placement::Refused);
    EXPECT_EQ(judged, 1) << "judging it takes credit, so it happens once";
    EXPECT_EQ(writes_, 1);
    display_.confirmed = true;
    Pull();
    EXPECT_EQ(taken_, Ids({1}));
    ExpectNothingLeaked();
}

TEST(WgcIngressReplacementTest, OnlyTheRateDecidesAboutAFrameThatTakesNoSlot) {
    using ce::capture_policy::DecideWgcIngressAdmission;
    using ce::capture_policy::DecideWgcIngressReplacement;
    for (const uint32_t freeSlots : {0u, 2u}) {
        SCOPED_TRACE(freeSlots);
        const auto refused = DecideWgcIngressAdmission(10, 18, 0, false, 60, 240, 240, 1.0, freeSlots, 2, false, 1.0);
        EXPECT_FALSE(refused.accept);
        EXPECT_TRUE(refused.softReservePressure || refused.hardReservePressure);
        EXPECT_TRUE(DecideWgcIngressReplacement(10, 18, 0, false, 60, 240, 240, 1.0, freeSlots, false, 1.0).accept);
        const auto noCredit = DecideWgcIngressReplacement(10, 18, 0, false, 60, 240, 240, 1.0, freeSlots, false, 0.25);
        EXPECT_FALSE(noCredit.accept);
        EXPECT_STREQ(noCredit.reason, "wgc_ingress_decimated_credit");
    }
}

// All frames of one callback, more than the pool has slots. The first ones used to be out of reach until its end.
TEST_F(WgcWaitingFramesTest, ABurstLargerThanThePoolEndsWithItsNewestFrames) {
    UsePool(3);
    display_.confirmed = false;
    for (int id = 1; id <= 7; ++id) {
        const PlacedFrame placed = Arrive(id);
        EXPECT_EQ(placed.outcome, Placement::Placed) << id;
        EXPECT_EQ(placed.replacedWaiting, id > 3) << id;
    }
    display_.confirmed = true;
    Pull();
    EXPECT_EQ(taken_, Ids({5, 6, 7}));
    EXPECT_EQ(spans_[0] + spans_[1] + spans_[2], 7u) << "the source keeps its rate for whoever estimates it";
    ExpectNothingLeaked();
}

TEST_F(WgcWaitingFramesTest, AReserveThatIsUsedUpIsLeftAloneByAReplacement) {
    UsePool(4);
    display_.confirmed = false;
    Arrive(1);
    Arrive(2);
    const PlacedFrame placed = Arrive(3, [](const auto& giveUpWaiting) { return giveUpWaiting(); });
    EXPECT_TRUE(placed.replacedWaiting);
    EXPECT_EQ(pool_->leasedCurrent, 2u) << "no further slot was taken, though two are free";
    display_.confirmed = true;
    Pull();
    EXPECT_EQ(taken_, Ids({2, 3}));
    ExpectNothingLeaked();
}

TEST_F(WgcWaitingFramesTest, AWaitingFrameBehindAConfirmedOneCanBeReplaced) {
    UsePool(3);
    Arrive(1);
    display_.confirmed = false;
    Arrive(2);
    Arrive(3);
    EXPECT_TRUE(Arrive(4).replacedWaiting);
    display_.confirmed = true;
    Pull();
    EXPECT_EQ(taken_, Ids({1, 3, 4}));
    ExpectNothingLeaked();
}

TEST_F(WgcWaitingFramesTest, AFullPoolWithoutWaitingFramesRefusesTheNewOne) {
    UsePool(2);
    Arrive(1);
    Arrive(2);
    const PlacedFrame placed = Arrive(3);
    EXPECT_EQ(placed.outcome, Placement::Saturated);
    EXPECT_EQ(placed.slotsInUse, 2u);
    EXPECT_EQ(writes_, 2);
    Pull();
    EXPECT_EQ(taken_, Ids({1, 2}));
    ExpectNothingLeaked();
}

TEST_F(WgcWaitingFramesTest, AFailedReplacementLeavesTheWaitingFrameInItsPlace) {
    for (const SlotWrite failure : {SlotWrite::Failed, SlotWrite::Busy}) {
        SCOPED_TRACE(static_cast<int>(failure));
        UsePool(2);
        taken_.clear();
        display_.confirmed = false;
        Arrive(1);
        Arrive(2);
        const PlacedFrame placed = Arrive(3, failure);
        EXPECT_EQ(placed.outcome, failure == SlotWrite::Failed ? Placement::Failed : Placement::Saturated);
        EXPECT_FALSE(placed.replacedWaiting);
        EXPECT_TRUE(placed.returnedWaiting) << "whoever asked for it meanwhile has to be told";
        display_.confirmed = true;
        Pull();
        EXPECT_EQ(taken_, Ids({1, 2}));
        ExpectNothingLeaked();
    }
}

TEST_F(WgcWaitingFramesTest, AFailedCopyIntoAFreeSlotGivesUpNothing) {
    UsePool(4);
    display_.confirmed = false;
    Arrive(1);
    const PlacedFrame placed = Arrive(2, SlotWrite::Failed);
    EXPECT_EQ(placed.outcome, Placement::Failed);
    EXPECT_FALSE(placed.replacedWaiting || placed.returnedWaiting);
    display_.confirmed = true;
    Pull();
    EXPECT_EQ(taken_, Ids({1}));
    ExpectNothingLeaked();
}

TEST_F(WgcWaitingFramesTest, ASpoiledSlotIsNeverShown) {
    UsePool(1);
    display_.confirmed = false;
    Arrive(1);
    const PlacedFrame placed = Arrive(2, SlotWrite::Spoiled);
    EXPECT_EQ(placed.outcome, Placement::Failed);
    EXPECT_FALSE(placed.lease.IsValid());
    EXPECT_EQ(queue_.Size(), 0u);
    ExpectNothingLeaked();
}

TEST_F(WgcWaitingFramesTest, NothingOvertakesAFrameWhileItIsBeingReplaced) {
    UsePool(2);
    display_.confirmed = false;
    Arrive(1);
    Arrive(2);
    duringWrite_ = [this] {
        display_.confirmed = true;
        EXPECT_EQ(Pull(), FrameTake::BeingReplaced);
    };
    Arrive(3, SlotWrite::Failed);
    EXPECT_TRUE(taken_.empty()) << "the first frame came back, and the second one must not be gone by then";
    duringWrite_ = nullptr;
    Pull();
    EXPECT_EQ(taken_, Ids({1, 2}));
    ExpectNothingLeaked();
}

TEST_F(WgcWaitingFramesTest, AnHdrSwitchDiscardsWhatHasTheColoursOfBefore) {
    UsePool(4);
    Arrive(1);
    display_.confirmed = false;
    Arrive(2);
    display_.changed = true;
    EXPECT_EQ(Pull(), FrameTake::Discarded);
    EXPECT_EQ(Pull(), FrameTake::Empty);
    Arrive(3);
    EXPECT_EQ(Deliver(), FrameTake::Discarded);
    EXPECT_TRUE(taken_.empty());
    ExpectNothingLeaked();
}

// The capture is reset or ends while a frame is being written over a waiting one.
TEST_F(WgcWaitingFramesTest, ClearingDuringAReplacementGivesEverySlotBackOnce) {
    for (const SlotWrite result : {SlotWrite::Written, SlotWrite::Failed}) {
        SCOPED_TRACE(static_cast<int>(result));
        UsePool(2);
        display_.confirmed = false;
        duringWrite_ = nullptr;
        Arrive(1);
        Arrive(2);
        duringWrite_ = [this] { queue_.Clear(); };
        Arrive(3, result);
        EXPECT_EQ(queue_.Size(), result == SlotWrite::Written ? 1u : 0u);
        queue_.Clear();
        ExpectNothingLeaked();
    }
}

TEST_F(WgcWaitingFramesTest, ASlotOfAnEarlierPoolIsOfNoUseToANewOne) {
    UsePool(1);
    display_.confirmed = false;
    Arrive(1);
    const auto before = pool_;
    content_.push_back(0);
    pool_ = std::make_shared<WgcPoolLeaseState>();
    pool_->Init(1, ++generation_);
    WgcPoolSlotLease elsewhere(pool_, 0, generation_);
    ASSERT_TRUE(pool_->TryAcquire(0));
    EXPECT_EQ(Arrive(2).outcome, Placement::Saturated);
    EXPECT_EQ(queue_.Size(), 1u);
    queue_.Clear();
    elsewhere.Reset();
    EXPECT_EQ(before->leasedCurrent, 0u);
    EXPECT_EQ(before->releaseMismatchCount, 0u);
    ExpectNothingLeaked();
}

TEST_F(WgcWaitingFramesTest, AQueueNobodyTakesFromKeepsTheNewestFrames) {
    constexpr int kArrived = static_cast<int>(Queue::kMaxFrames) + 5;
    UsePool(kArrived);
    display_.confirmed = false;
    for (int id = 1; id <= kArrived; ++id)
        Arrive(id);
    display_.confirmed = true;
    Pull();
    ASSERT_EQ(taken_.size(), Queue::kMaxFrames);
    EXPECT_EQ(taken_.front(), 6);
    EXPECT_EQ(taken_.back(), kArrived);
    EXPECT_EQ(spans_.front(), 6u) << "it stands for the five that were dropped before it as well";
    EXPECT_TRUE(std::all_of(spans_.begin() + 1, spans_.end(), [](uint32_t span) { return span == 1; }));
    ExpectNothingLeaked();
}

// Beyond the limit it is a gap and no longer a thinned source. What is added later must not make it look like one again.
TEST_F(WgcWaitingFramesTest, AFrameThatStandsForTooManyCountsAsAGap) {
    constexpr int kMost = static_cast<int>(ce::capture_policy::kWgcMaxSourceFrameSpan);
    const auto spanAfterReplacing = [this](int arrived) {
        UsePool(1);
        spans_.clear();
        display_.confirmed = false;
        for (int id = 1; id <= arrived; ++id)
            Arrive(id);
        display_.confirmed = true;
        Pull();
        ExpectNothingLeaked();
        return spans_.size() == 1 ? spans_.front() : 0u;
    };
    EXPECT_EQ(spanAfterReplacing(kMost), static_cast<uint32_t>(kMost));
    EXPECT_EQ(spanAfterReplacing(kMost + 1), 1u);
    EXPECT_EQ(spanAfterReplacing(kMost + 10), 1u);

    const int kArrived = static_cast<int>(Queue::kMaxFrames) + kMost;
    UsePool(static_cast<uint32_t>(kArrived));
    spans_.clear();
    display_.confirmed = false;
    for (int id = 1; id <= kArrived; ++id)
        Arrive(id);
    display_.confirmed = true;
    Pull();
    ASSERT_EQ(spans_.size(), Queue::kMaxFrames);
    EXPECT_EQ(spans_.front(), 1u) << "dropped by the queue instead of replaced";
    ExpectNothingLeaked();
}

// The thread the frames arrive on and the one that owns the capture both hand them over, while the display goes in and
// out of doubt.
TEST_F(WgcWaitingFramesTest, TwoThreadsThatDeliverNeitherRepeatNorSwapFrames) {
    constexpr int kArriving = 20'000;
    UsePool(8);
    std::atomic<bool> over{false};
    std::thread owner([&] {
        while (!over) {
            display_.confirmed = !display_.confirmed;
            Deliver();
            std::this_thread::yield();
        }
    });
    for (int id = 1; id <= kArriving; ++id) {
        Arrive(id);
        Deliver();
    }
    over = true;
    owner.join();
    Arrive(kArriving + 1);
    display_.confirmed = true;
    EXPECT_EQ(Deliver(), FrameTake::Empty);
    ASSERT_FALSE(taken_.empty());
    EXPECT_TRUE(std::adjacent_find(taken_.begin(), taken_.end(), std::greater_equal<>()) == taken_.end())
        << "each one once and in order";
    EXPECT_EQ(taken_.back(), kArriving + 1) << "the last one, after which nothing comes";
    ExpectNothingLeaked();
}
