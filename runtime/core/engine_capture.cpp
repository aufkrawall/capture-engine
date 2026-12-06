// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The engine's half of the API 2.3 hotkey capture (runtime/desktop/hotkey_input_hook.h): the admitted begin waits here
// for the chord the keyboard hook publishes, and the two events it owes - the completion and the chord - are emitted
// from the engine thread, never from the hook.
#include "runtime/core/engine_internal.h"

#include "common/logging/logging.h"
#include "runtime/desktop/hotkey_input_hook.h"

#include <string_view>
#include <utility>

namespace ce::engine {

// The capture the keyboard hook has been running since admission. The chord arrives as the hook published it - a
// virtual key and the modifier state - because the hook thread does no formatting; the config text is written here.
void Engine::StartHotkeyCapture(PendingCommand& pending) {
    CapturePending capture;
    capture.request = pending.request;
    capture.completion = std::move(pending.completion);
    capture.chord = std::move(pending.chord);
    if (capturePending_) {
        // Admission refuses a second begin while one runs, so this is unreachable. Both announcements are still
        // made rather than dropping a reserved completion, which would leave a client waiting forever.
        LogError("[Hotkey] capture request=%llu refused: request=%llu is still being recorded",
                 static_cast<unsigned long long>(capture.request),
                 static_cast<unsigned long long>(capturePending_->request));
        shared_.events->PushReserved(std::move(capture.completion),
                                     CommandCompletedEvent(capture.request, CE_E_BUSY, "a hotkey capture is running"));
        shared_.events->PushReserved(std::move(capture.chord), HotkeyCapturedEvent(capture.request, CE_E_BUSY, {}));
        return;
    }
    capturePending_ = std::move(capture);
    LogInfo("[Hotkey] capture armed request=%llu", static_cast<unsigned long long>(capturePending_->request));
}

// One tick of the armed capture: end it at its deadline, and report the end the hook published.
void Engine::CollectHotkeyCapture() {
    if (!capturePending_)
        return;  // nothing waits: an end published first is reported once its begin has arrived
    ExpireHotkeyCapture(GetTickCount64());
    HotkeyCaptureEvent captured;
    if (!TakeHotkeyCaptureEnd(captured))
        return;
    ReportHotkeyCapture(captured);
}

// The two events an accepted begin owes, in the order the API promises: the completion, then the chord. The chord text
// is exactly what the [Hotkeys] loader reads back, and the empty chord says the capture recorded nothing.
void Engine::ReportHotkeyCapture(const HotkeyCaptureEvent& captured) {
    if (!capturePending_)
        return;  // a capture without an admitted begin has no request to answer
    CapturePending pending = std::move(*capturePending_);
    capturePending_.reset();

    char combo[kHotkeyComboTextCapacity] = {};
    size_t comboLength = 0;
    ce_status_t status = CE_E_TIMEOUT;
    const char* message = "the capture timed out";
    switch (captured.end) {
        case HotkeyCaptureEnd::Captured:
            comboLength = WriteHotkeyComboText(combo, sizeof(combo), captured.vkey, captured.modifiers);
            // A key the loader cannot spell never completes a capture, so this only fails for a chord that cannot
            // be reported at all.
            status = comboLength != 0 ? CE_OK : CE_E_INTERNAL;
            message = comboLength != 0 ? "the chord was recorded" : "the recorded chord has no [Hotkeys] spelling";
            break;
        case HotkeyCaptureEnd::Canceled:
            status = CE_E_CANCELED;
            message = "the capture was canceled";
            break;
        case HotkeyCaptureEnd::TimedOut:
            break;
        case HotkeyCaptureEnd::None:
            status = CE_E_INTERNAL;
            message = "the capture ended without a result";
            break;
    }
    shared_.events->PushReserved(std::move(pending.completion),
                                 CommandCompletedEvent(pending.request, status, message));
    shared_.events->PushReserved(std::move(pending.chord),
                                 HotkeyCapturedEvent(pending.request, status, std::string_view(combo, comboLength)));
    LogInfo("[Hotkey] capture ended request=%llu status=%s combo=\"%s\"",
            static_cast<unsigned long long>(pending.request), ce_status_string(status), combo);
}

// The runtime is going away. A capture whose begin was accepted is owed its two events even here: a capture that
// already ended keeps the chord it recorded, because stopping the hotkeys keeps the end the hook published, and one
// that was still running recorded nothing. Only what a begin that never ran left behind in the hook is dropped.
void Engine::StopHotkeyCapture() {
    if (capturePending_) {
        CancelHotkeyCapture();
        HotkeyCaptureEvent captured;
        if (!TakeHotkeyCaptureEnd(captured)) {
            captured.end = HotkeyCaptureEnd::Canceled;
            captured.vkey = 0;
            captured.modifiers = HotkeyModifierState();
        }
        ReportHotkeyCapture(captured);
    }
    DiscardHotkeyCapture();
}

}  // namespace ce::engine
