// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The one wording of the runtime events the app tells the user about (frontend/app/runtime_notice.h): the tray
// balloon and the web page's toast show the same line, with the file's leaf name only.
#include "frontend/app/runtime_notice.h"

#include <gtest/gtest.h>

namespace {

using ce::frontend::DescribeRuntimeNotice;

ce_event_t Event(int32_t type, ce_status_t status, const char* path, const char* message) {
    ce_event_t event{};
    event.struct_size = sizeof(event);
    event.type = type;
    event.status = status;
    event.message = message;
    event.data.finalized.output_path = path;
    return event;
}

TEST(FrontendRuntimeNotice, ASavedReplayNamesItsFileWithoutTheFolder) {
    const auto notice =
        DescribeRuntimeNotice(Event(CE_EVENT_REPLAY_SAVED, CE_OK, "D:\\Captures\\Replays\\clip 01.mp4", nullptr));
    if (!notice)
        FAIL() << "notice has no value";
    EXPECT_EQ(notice->text, "Replay saved: clip 01.mp4");
    EXPECT_FALSE(notice->error);
}

TEST(FrontendRuntimeNotice, ADegradedSaveKeepsItsHint) {
    const auto notice = DescribeRuntimeNotice(
        Event(CE_EVENT_REPLAY_SAVED, CE_OK, "C:\\r\\clip.mkv", "the first 2 s of audio were lost"));
    if (!notice)
        FAIL() << "notice has no value";
    EXPECT_EQ(notice->text, "Replay saved: clip.mkv - the first 2 s of audio were lost");
}

TEST(FrontendRuntimeNotice, AFailedSaveIsAnErrorWithItsReason) {
    const auto with_reason =
        DescribeRuntimeNotice(Event(CE_EVENT_REPLAY_SAVED, CE_E_INTERNAL, nullptr, "the disk is full"));
    if (!with_reason)
        FAIL() << "with_reason has no value";
    EXPECT_EQ(with_reason->text, "Replay save failed: the disk is full");
    EXPECT_TRUE(with_reason->error);
    const auto without = DescribeRuntimeNotice(Event(CE_EVENT_REPLAY_SAVED, CE_E_INTERNAL, nullptr, nullptr));
    if (!without)
        FAIL() << "without has no value";
    EXPECT_EQ(without->text, "Replay save failed: the clip was not saved");
}

TEST(FrontendRuntimeNotice, ARecoveredRecordingNamesItsFile) {
    const auto notice = DescribeRuntimeNotice(
        Event(CE_EVENT_RECORDING_RECOVERED, CE_OK, "C:\\Videos\\Game 2026-12-04.mp4", nullptr));
    if (!notice)
        FAIL() << "notice has no value";
    EXPECT_EQ(notice->text, "Recovered an interrupted recording: Game 2026-12-04.mp4");
    EXPECT_FALSE(notice->error);
}

TEST(FrontendRuntimeNotice, OtherEventsHaveNoNotice) {
    EXPECT_FALSE(DescribeRuntimeNotice(Event(CE_EVENT_RECORDING_STATE, CE_OK, nullptr, nullptr)).has_value());
    EXPECT_FALSE(DescribeRuntimeNotice(Event(CE_EVENT_SCREENSHOT, CE_OK, nullptr, nullptr)).has_value());
}

}  // namespace
