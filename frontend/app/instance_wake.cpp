// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/app/instance_wake.h"

namespace ce::frontend {

UINT RegisterWakeMessageWin32(const std::wstring& name) {
    return RegisterWindowMessageW(name.c_str());
}

HWND FindWakeWindowWin32(const std::wstring& windowClass) {
    return FindWindowW(windowClass.c_str(), nullptr);
}

bool AllowWakeMessageWin32(HWND window, UINT message) {
    return ChangeWindowMessageFilterEx(window, message, MSGFLT_ALLOW, nullptr) != FALSE;
}

bool PostWakeMessageWin32(HWND window, UINT message) {
    return PostMessageW(window, message, 0, 0) != FALSE;
}

WakeResult TryWakeRunningFrontend(const WakeNames& names, const WakeSeams& seams, WakeIntent intent) noexcept {
    if (!seams.register_message || !seams.find_window || !seams.allow_message || !seams.post_message)
        return WakeResult::Failed;
    try {
        const UINT message = seams.register_message(names.messageName);
        if (message == 0)
            return WakeResult::Failed;
        const HWND window = seams.find_window(names.windowClass);
        if (window == nullptr)
            return WakeResult::NotRunning;
        if (intent == WakeIntent::Quiet)
            return WakeResult::Woken;  // "it is running": exit without a runtime and without opening anything
        (void)seams.allow_message(window, message);
        return seams.post_message(window, message) ? WakeResult::Woken : WakeResult::Failed;
    } catch (...) {
        return WakeResult::Failed;
    }
}

}  // namespace ce::frontend
