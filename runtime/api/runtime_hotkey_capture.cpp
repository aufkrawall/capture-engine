// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// ce_hotkey_capture_begin / ce_hotkey_capture_cancel: record the next chord the user presses for a hotkey field.
#include "include/cengine/cengine.h"

#include "common/logging/logging.h"
#include "runtime/api/runtime_handle.h"
#include "runtime/core/core.h"

#include <utility>

extern "C" ce_status_t ce_hotkey_capture_begin(ce_runtime_t* runtime, uint32_t timeout_ms, ce_request_t* out) {
    return ce::capi::RunGuarded("ce_hotkey_capture_begin", [&]() -> ce_status_t {
        if (out)
            *out = 0;
        ce_runtime* live = ce::capi::ResolveRuntime(runtime, "ce_hotkey_capture_begin");
        if (!live)
            return CE_E_INVALID_ARGUMENT;
        // Above the maximum the capture would outlive what a hotkey field can wait for; 0 selects the default.
        if (timeout_ms > CE_HOTKEY_CAPTURE_TIMEOUT_MAX_MS)
            return CE_E_INVALID_ARGUMENT;
        ce::engine::Command command;
        command.kind = ce::engine::CommandKind::HotkeyCaptureBegin;
        command.timeoutMs = timeout_ms;
        // Admission arms the capture, because "one capture at a time" has to be answered on this thread: a second
        // begin is CE_E_BUSY here, and nothing is queued for it. The command itself completes when the capture ends.
        const ce::engine::Admission admission = live->engine->Submit(std::move(command));
        if (admission.status != CE_OK) {
            LogDebug("[CApi] ce_hotkey_capture_begin not admitted: %s", ce_status_string(admission.status));
            return admission.status;
        }
        if (out)
            *out = admission.request;
        return CE_OK;
    });
}

extern "C" ce_status_t ce_hotkey_capture_cancel(ce_runtime_t* runtime) {
    return ce::capi::RunGuarded("ce_hotkey_capture_cancel", [&]() -> ce_status_t {
        ce_runtime* live = ce::capi::ResolveRuntime(runtime, "ce_hotkey_capture_cancel");
        if (!live)
            return CE_E_INVALID_ARGUMENT;
        // The capture ends on the calling thread, because the answer has to say whether one was running. The engine
        // reports the end itself, which is why the begin's completion follows rather than a completion of this call.
        return live->engine->CancelHotkeyCapture() ? CE_OK : CE_E_INVALID_STATE;
    });
}
