// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The hotkey capture entry points of the C ABI, called exactly as a client calls them. The answers a settings page acts
// on are synchronous - CE_E_BUSY, CE_E_INVALID_STATE, CE_E_INVALID_ARGUMENT, CE_E_UNSUPPORTED - and the begin's
// completion plus the recorded chord follow when the capture ends. The runtime is the shared C-ABI fixture
// (capi_telemetry_harness.h): a real engine over fake helper children, a keyboard hook stated as installed where a test
// wants a chord, and no helper spawns. Every wait is on a runtime event with a generous bound; nothing sleeps.
#include "capi_telemetry_harness.h"

#include "include/cengine/cengine.h"
#include "runtime/desktop/hotkey_input_hook.h"

#include <gtest/gtest.h>

#include <functional>
#include <string>

namespace {

using capi_telemetry_test::CapiTelemetryTest;
using capi_telemetry_test::kMaxEventReads;
using capi_telemetry_test::kWaitMs;

// Reads events until `match` accepts one, releasing every event it passes. The match sees the event while it is alive,
// which is what the chord's text needs.
bool WaitForEvent(ce_runtime_t* rt, const std::function<bool(const ce_event_t&)>& match) {
    for (int reads = 0; reads < kMaxEventReads; ++reads) {
        const ce_event_t* event = nullptr;
        if (ce_runtime_next_event(rt, kWaitMs, &event) != CE_OK || !event)
            return false;
        const bool matched = match(*event);
        EXPECT_EQ(ce_runtime_release_event(rt, event), CE_OK);
        if (matched)
            return true;
    }
    return false;
}

class CapiHotkeyCaptureTest : public CapiTelemetryTest {};

// The hook arms with its own constant rather than with the macro, because the desktop layer may not include the public
// header. This is then the only thing holding the published value and the armed value together; without it a change to
// either would make "0 selects the default" mean 5 s to the caller and something else to the capture.
TEST(CapiHotkeyCaptureContractTest, ThePublishedDefaultIsTheValueTheHookArmsWith) {
    EXPECT_EQ(CE_HOTKEY_CAPTURE_TIMEOUT_DEFAULT_MS, kHotkeyCaptureTimeoutDefaultMs);
}

TEST_F(CapiHotkeyCaptureTest, BeginArmsOneCaptureAtATimeAndCancelAnswersWhetherOneRan) {
    ce_request_t request = 0;
    EXPECT_EQ(ce_hotkey_capture_begin(nullptr, 0, &request), CE_E_INVALID_ARGUMENT);
    EXPECT_EQ(ce_hotkey_capture_cancel(nullptr), CE_E_INVALID_ARGUMENT);

    ce_runtime_t* rt = CreateReady();
    ASSERT_NE(rt, nullptr);
    EXPECT_EQ(ce_hotkey_capture_cancel(rt), CE_E_INVALID_STATE) << "nothing is armed";

    request = 7;
    EXPECT_EQ(ce_hotkey_capture_begin(rt, CE_HOTKEY_CAPTURE_TIMEOUT_MAX_MS + 1, &request), CE_E_INVALID_ARGUMENT);
    EXPECT_EQ(request, 0u) << "a refused begin hands out no request";

    ASSERT_EQ(ce_hotkey_capture_begin(rt, 0, &request), CE_OK);
    ASSERT_NE(request, 0u);
    ce_request_t second = 0;
    EXPECT_EQ(ce_hotkey_capture_begin(rt, 0, &second), CE_E_BUSY) << "one capture at a time";
    EXPECT_EQ(second, 0u);

    ASSERT_EQ(ce_hotkey_capture_cancel(rt), CE_OK);
    EXPECT_EQ(ce_hotkey_capture_cancel(rt), CE_E_INVALID_STATE) << "the capture already ended";

    ce_status_t completion = CE_OK;
    ASSERT_TRUE(WaitForEvent(rt, [&](const ce_event_t& event) {
        if (event.type != CE_EVENT_COMMAND_COMPLETED || event.request != request)
            return false;
        completion = event.status;
        return true;
    }));
    EXPECT_EQ(completion, CE_E_CANCELED);
    std::string combo = "unread";
    ASSERT_TRUE(WaitForEvent(rt, [&](const ce_event_t& event) {
        if (event.type != CE_EVENT_HOTKEY_CAPTURED || event.request != request)
            return false;
        combo = event.data.hotkey_captured.combo ? event.data.hotkey_captured.combo : "<null>";
        return true;
    }));
    EXPECT_EQ(combo, "") << "a canceled capture records nothing";

    // The capture is spent, so the next begin is admitted again and reports the chord the hook recorded.
    ASSERT_EQ(ce_hotkey_capture_begin(rt, 0, &second), CE_OK);
    HotkeyModifierState modifiers;
    modifiers.ctrl = true;
    modifiers.shift = true;
    const HotkeyCaptureKey key =
        ObserveHotkeyCaptureKey(HotkeyKeyAction::KeyDown, VK_F10, modifiers, GetTickCount64(), false);
    ASSERT_TRUE(key.consume);
    ASSERT_TRUE(WaitForEvent(rt, [&](const ce_event_t& event) {
        return event.type == CE_EVENT_COMMAND_COMPLETED && event.request == second && event.status == CE_OK;
    }));
    combo = "unread";
    ASSERT_TRUE(WaitForEvent(rt, [&](const ce_event_t& event) {
        if (event.type != CE_EVENT_HOTKEY_CAPTURED || event.request != second)
            return false;
        combo = event.data.hotkey_captured.combo ? event.data.hotkey_captured.combo : "<null>";
        return true;
    }));
    EXPECT_EQ(combo, "CTRL+SHIFT+F10") << "the text [Hotkeys] would hold";
    EXPECT_FALSE(IsHotkeyCaptureArmed());
}

// The answer a settings page acts on: a runtime that cannot observe a key refuses the capture instead of letting the
// page wait out a timeout nothing could shorten.
TEST_F(CapiHotkeyCaptureTest, ABeginWithoutAKeyboardHookIsRefused) {
    hookActive_ = false;
    ce_runtime_t* rt = CreateReady();
    ASSERT_NE(rt, nullptr);
    ce_request_t request = 7;
    EXPECT_EQ(ce_hotkey_capture_begin(rt, 0, &request), CE_E_UNSUPPORTED);
    EXPECT_EQ(request, 0u) << "a refused begin hands out no request";
    EXPECT_EQ(ce_hotkey_capture_cancel(rt), CE_E_INVALID_STATE) << "nothing was armed";
}

}  // namespace
