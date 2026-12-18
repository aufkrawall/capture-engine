#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <deque>
#include <vector>

#include "common/capture/capture_pipeline_policy.h"
#include "common/capture/frame_timing_utils.h"

namespace policy = ce::capture_policy;

// A recording whose encoder thread stood still for a while owes every output slot of that time. What
// it shows in those slots has to belong to them: the audio runs on regardless, so a picture taken
// after the stall and shown in a slot from its beginning is early by the whole stall.
namespace {

constexpr int64_t kQpc = 10'000'000;
constexpr int64_t kMs = kQpc / 1000;
constexpr int64_t kLiveStart = 50 * kQpc;

struct Frame {
    int64_t timestamp = 0;
    int64_t selectionTimestamp = 0;
};

struct ShownSlot {
    int64_t targetQpc = 0;   // the moment this slot has to show
    int64_t contentQpc = 0;  // the moment it does show
    bool fresh = false;
};

struct StallRun {
    int fps = 120;
    int sourceFps = 140;
    int64_t contentDelayQpc = 318 * kMs / 10;
    int64_t stallStartQpc = kLiveStart + kQpc;
    int64_t stallQpc = 1100 * kMs;
    int64_t endQpc = kLiveStart + 5 * kQpc;
    size_t bufferLimit = 14;
    size_t tailFrames = 1;
};

// The encoder loop of a hooked game, reduced to its decisions, with the product's own policy for each.
std::vector<ShownSlot> Record(const StallRun& run) {
    const int64_t slotInterval = kQpc / run.fps;
    const int64_t tolerance = policy::GetInjectCfrSelectionLeadToleranceQpc(slotInterval);
    std::deque<Frame> buffered;
    std::vector<ShownSlot> shown;
    int64_t nextSourceQpc = kLiveStart - run.contentDelayQpc;
    int64_t wakeQpc = kLiveStart;
    int64_t lastContent = 0;
    uint64_t ticksOutput = 0;
    bool recovering = false;
    bool stalled = false;

    const auto showSlot = [&](int64_t slotQpc) {
        const int64_t target = slotQpc - run.contentDelayQpc;
        const size_t available = buffered.size() > run.tailFrames ? buffered.size() - run.tailFrames : 0;
        const size_t best = SelectFrameClosestToTimestampIf(
            buffered, available, target, [&](const Frame& frame) { return frame.timestamp > lastContent; });
        const bool fresh =
            best < available &&
            policy::DecideCfrNearestPlayout(buffered[best].timestamp, target, tolerance, lastContent).emit;
        if (fresh) {
            lastContent = buffered[best].timestamp;
            buffered.erase(buffered.begin(), buffered.begin() + static_cast<std::ptrdiff_t>(best) + 1);
        }
        shown.push_back({kLiveStart + static_cast<int64_t>(ticksOutput) * kQpc / run.fps - run.contentDelayQpc,
                         lastContent, fresh});
        ++ticksOutput;
    };

    while (wakeQpc < run.endQpc) {
        if (!stalled && wakeQpc >= run.stallStartQpc) {
            stalled = true;
            wakeQpc = run.stallStartQpc + run.stallQpc;  // the timer rebase after the stall
        }
        while (nextSourceQpc <= wakeQpc) {
            // Nobody returned a slot during the stall, so the game could publish only what the ring holds.
            const bool ringFull = stalled && nextSourceQpc > run.stallStartQpc &&
                                  nextSourceQpc <= run.stallStartQpc + run.stallQpc && buffered.size() >= 16;
            if (!ringFull) {
                buffered.push_back({nextSourceQpc, nextSourceQpc});
            }
            nextSourceQpc += kQpc / run.sourceFps;
        }
        const int64_t slotQpc =
            policy::ResolveCfrSlotQpc(false, true, kLiveStart, ticksOutput, kQpc, run.fps, wakeQpc);
        while (buffered.size() > run.bufferLimit) {
            const size_t index = policy::ChooseInjectFrameToGiveUp(
                buffered.size(), run.tailFrames, slotQpc - run.contentDelayQpc, tolerance,
                [&](size_t i) { return buffered[i].timestamp; });
            buffered.erase(buffered.begin() + static_cast<std::ptrdiff_t>(index));
        }
        const uint32_t owed = policy::GetCfrOutputShortfallTicks(
            static_cast<uint64_t>((wakeQpc - kLiveStart) * run.fps / kQpc) + 1, ticksOutput);
        recovering = policy::GetInjectCfrRecoveryActive(recovering, true, false, owed);
        const uint32_t ticks = policy::GetInjectCfrCatchupTicksThisLoop(owed, recovering);
        for (uint32_t tick = 0; tick < ticks; ++tick) {
            showSlot(slotQpc + static_cast<int64_t>(tick) * slotInterval);
        }
        wakeQpc += slotInterval;
    }
    return shown;
}

int64_t ToMs(int64_t qpc) {
    return qpc / kMs;
}

}  // namespace

TEST(CfrStallRecoveryTest, NoPictureIsShownBeforeItsTimeAfterAStall) {
    // The stall of a real recording: 1.1 s while the log file could not be written (2026-12-18). Its
    // pictures ran up to a second ahead of the sound until the overdue slots were repaid.
    for (const int fps : {30, 60, 120, 144}) {
        for (const int64_t stallMs : {80, 160, 320, 1100, 4000}) {
            StallRun run;
            run.fps = fps;
            run.stallQpc = stallMs * kMs;
            run.endQpc = run.stallStartQpc + 3 * run.stallQpc + kQpc;
            const int64_t tolerance = policy::GetInjectCfrSelectionLeadToleranceQpc(kQpc / fps);
            for (const ShownSlot& slot : Record(run)) {
                ASSERT_LE(slot.contentQpc, slot.targetQpc + tolerance + 1)
                    << fps << " fps, stall of " << stallMs << " ms: "
                    << ToMs(slot.contentQpc - slot.targetQpc) << " ms early";
            }
        }
    }
}

TEST(CfrStallRecoveryTest, PictureAndSoundStayTogetherOnceTheSlotsAreRepaid) {
    StallRun run;
    const std::vector<ShownSlot> shown = Record(run);
    const int64_t repaidQpc = run.stallStartQpc + 3 * run.stallQpc;
    size_t checked = 0;
    for (const ShownSlot& slot : shown) {
        if (slot.targetQpc < repaidQpc)
            continue;
        ++checked;
        ASSERT_LE(std::abs(slot.contentQpc - slot.targetQpc), kQpc / run.fps)
            << "at " << ToMs(slot.targetQpc - kLiveStart) << " ms";
    }
    EXPECT_GT(checked, 20u);
}

TEST(CfrStallRecoveryTest, MotionContinuesWhileOverdueSlotsAreRepaid) {
    // The stall itself is lost, nobody captured it. From its end on the source delivers again, and the
    // few pictures the ring can hold until their slots come round have to cover the whole catch-up.
    const StallRun run;
    const std::vector<ShownSlot> shown = Record(run);
    const int64_t stallEndQpc = run.stallStartQpc + run.stallQpc;
    int64_t lastFreshTarget = 0;
    int64_t longestFreezeQpc = 0;
    int freshWhileRepaying = 0;
    for (const ShownSlot& slot : shown) {
        if (!slot.fresh || slot.targetQpc < stallEndQpc)
            continue;
        if (lastFreshTarget > 0)
            longestFreezeQpc = std::max(longestFreezeQpc, slot.targetQpc - lastFreshTarget);
        lastFreshTarget = slot.targetQpc;
        if (slot.targetQpc < stallEndQpc + run.stallQpc)
            ++freshWhileRepaying;
    }
    EXPECT_LE(ToMs(longestFreezeQpc), 100);
    EXPECT_GE(freshWhileRepaying, 20);
}

TEST(CfrStallRecoveryTest, AnUndisturbedRecordingShowsEveryPictureInItsSlot) {
    StallRun run;
    run.stallStartQpc = run.endQpc + kQpc;
    size_t repeats = 0;
    for (const ShownSlot& slot : Record(run)) {
        repeats += slot.fresh ? 0 : 1;
        if (slot.contentQpc > 0) {
            EXPECT_LE(std::abs(slot.contentQpc - slot.targetQpc), kQpc / run.fps);
        }
    }
    EXPECT_LE(repeats, 3u);  // the first slots, before the source has filled the tail
}

TEST(CfrStallRecoveryTest, ALiveCfrPassFillsTheNextGridSlotWhateverTheWakeTimeSays) {
    const int64_t rebasedWake = kLiveStart + 2 * kQpc;
    EXPECT_EQ(policy::ResolveCfrSlotQpc(false, true, kLiveStart, 120, kQpc, 120, rebasedWake), kLiveStart + kQpc);
    // Before the recording is live, before its first frame fixed the grid, and without a fixed rate,
    // the wake time is all there is.
    EXPECT_EQ(policy::ResolveCfrSlotQpc(false, false, kLiveStart, 120, kQpc, 120, rebasedWake), rebasedWake);
    EXPECT_EQ(policy::ResolveCfrSlotQpc(false, true, 0, 0, kQpc, 120, rebasedWake), rebasedWake);
    EXPECT_EQ(policy::ResolveCfrSlotQpc(true, true, kLiveStart, 120, kQpc, 120, rebasedWake), rebasedWake);
}

TEST(CfrStallRecoveryTest, AFullBufferGivesUpThePictureThatIsMissedLeast) {
    const auto choose = [](const std::vector<int64_t>& frames, size_t tail, int64_t target) {
        return policy::ChooseInjectFrameToGiveUp(frames.size(), tail, target, 5,
                                                 [&](size_t index) { return frames[index]; });
    };
    EXPECT_EQ(choose({100, 200, 300, 400}, 1, 150), 0u);   // its slot has passed
    EXPECT_EQ(choose({100, 200, 300, 400}, 1, 100), 2u);   // all equally dense: the newest before the tail
    EXPECT_EQ(choose({100, 150, 400, 600, 800, 1000}, 1, 100), 1u);
    EXPECT_EQ(choose({100, 300, 400, 500, 700, 900}, 1, 100), 2u);
    EXPECT_EQ(choose({100, 200}, 1, 100), 0u);             // nothing between the front and the tail
    EXPECT_EQ(choose({100, 200, 300}, 0, 100), 1u);
}

TEST(CfrStallRecoveryTest, RoomMadeAtOnceLeavesNoHole) {
    // Screen capture gives up 17 of 58 pictures at a time when its pool runs short (Fortnite, 2026-12-18). Taking
    // the newest ones left 118 ms without a picture a moment later.
    std::vector<int64_t> frames;
    frames.reserve(58);
    for (int64_t index = 0; index < 58; ++index)
        frames.push_back(index * kQpc / 144);
    const int64_t oldest = frames.front();
    const int64_t newest = frames.back();
    for (int given = 0; given < 17; ++given) {
        const size_t chosen =
            policy::ChooseFrameMissedLeast(frames.size(), 1, [&](size_t index) { return frames[index]; });
        ASSERT_LT(chosen, frames.size());
        frames.erase(frames.begin() + static_cast<std::ptrdiff_t>(chosen));
    }
    EXPECT_EQ(frames.front(), oldest);
    EXPECT_EQ(frames.back(), newest);
    int64_t widest = 0;
    for (size_t index = 1; index < frames.size(); ++index)
        widest = std::max(widest, frames[index] - frames[index - 1]);
    EXPECT_LE(widest, 2 * kQpc / 144 + 1);

    const auto none = [](size_t) { return int64_t{0}; };
    EXPECT_EQ(policy::ChooseFrameMissedLeast(0, 1, none), 0u);
    EXPECT_EQ(policy::ChooseFrameMissedLeast(1, 1, none), 1u);
    EXPECT_EQ(policy::ChooseFrameMissedLeast(2, 1, none), 2u);
    EXPECT_EQ(policy::ChooseFrameMissedLeast(3, 5, none), 3u);
}
