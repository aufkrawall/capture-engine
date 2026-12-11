// The tray menu's recording and streaming items (frontend/tray/tray_recording_items.h): what each says, whether it can
// be clicked, and whether it starts or stops, for every activity of the runtime.
#include "frontend/tray/tray_recording_items.h"

#include <gtest/gtest.h>

#include <string>

namespace {

using ce::frontend::SelectTrayRecordingItems;
using ce::frontend::TrayActivity;
using ce::frontend::TrayRecordingItem;
using ce::frontend::TrayRecordingItems;

TrayRecordingItems Items(TrayActivity activity, bool streamingAvailable = true, bool ready = true) {
    return SelectTrayRecordingItems({ready, activity, streamingAvailable});
}

void ExpectItem(const TrayRecordingItem& item, const wchar_t* text, bool enabled, bool stops) {
    EXPECT_EQ(std::wstring(item.text), text);
    EXPECT_EQ(item.enabled, enabled);
    EXPECT_EQ(item.stops, stops);
}

TEST(TrayRecordingItemsTest, AnIdleTrayOffersBothStarts) {
    const TrayRecordingItems items = Items(TrayActivity::Idle);
    ExpectItem(items.record, L"Start recording", true, false);
    ExpectItem(items.stream, L"Start streaming", true, false);
    EXPECT_TRUE(items.replayToggleEnabled);
}

TEST(TrayRecordingItemsTest, StreamingIsGrayedUntilItIsSetUp) {
    const TrayRecordingItems items = Items(TrayActivity::Idle, false);
    ExpectItem(items.record, L"Start recording", true, false);
    ExpectItem(items.stream, L"Start streaming", false, false);
}

TEST(TrayRecordingItemsTest, TheRunningOneOffersItsStopAndGraysTheOther) {
    const TrayRecordingItems recording = Items(TrayActivity::Recording);
    ExpectItem(recording.record, L"Stop recording", true, true);
    ExpectItem(recording.stream, L"Start streaming", false, false);
    EXPECT_FALSE(recording.replayToggleEnabled);

    const TrayRecordingItems streaming = Items(TrayActivity::Streaming);
    ExpectItem(streaming.record, L"Start recording", false, false);
    ExpectItem(streaming.stream, L"Stop streaming", true, true);
    EXPECT_FALSE(streaming.replayToggleEnabled);
}

// Turning streaming off in the settings must not take away the way to end a stream that is live.
TEST(TrayRecordingItemsTest, ALiveStreamCanAlwaysBeStopped) {
    ExpectItem(Items(TrayActivity::Streaming, false).stream, L"Stop streaming", true, true);
}

TEST(TrayRecordingItemsTest, AReplayBufferBlocksNeitherStart) {
    const TrayRecordingItems items = Items(TrayActivity::ReplayBuffer);
    ExpectItem(items.record, L"Start recording", true, false);
    ExpectItem(items.stream, L"Start streaming", true, false);
    EXPECT_TRUE(items.replayActive);
    EXPECT_TRUE(items.replayToggleEnabled);
}

TEST(TrayRecordingItemsTest, NothingCanBeClickedBeforeTheRuntimeIsReady) {
    const TrayRecordingItems items = Items(TrayActivity::Idle, true, false);
    EXPECT_FALSE(items.record.enabled);
    EXPECT_FALSE(items.stream.enabled);
}

}  // namespace
