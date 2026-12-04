// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include <gtest/gtest.h>

#include "frontend/app/instance_wake.h"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

// The wake message against a window this test owns (plan 4.3). The running tray's window is a hidden top-level window
// of class CaptureEngineTray (frontend/tray/tray.cpp), and FindWindowW sees only top-level windows, so the receiver
// has the same shape: hidden, never shown, unique class and message names so a real tray or a parallel run is never
// reached.
namespace {

using ce::frontend::TryWakeRunningFrontend;
using ce::frontend::WakeNames;
using ce::frontend::WakeResult;
using ce::frontend::WakeSeams;

std::wstring UniqueName(const wchar_t* stem) {
    static std::atomic<unsigned> counter{0};
    return std::wstring(stem) + L"_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
           std::to_wstring(counter.fetch_add(1));
}

// What the receiver window saw.
struct Receiver {
    UINT message = 0;
    UINT lastMessage = 0;
    int received = 0;
};

LRESULT CALLBACK ReceiverWindowProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    }
    auto* receiver = reinterpret_cast<Receiver*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (receiver != nullptr && receiver->message != 0 && message == receiver->message) {
        ++receiver->received;
        receiver->lastMessage = message;
        return 0;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

class TestWindow {
public:
    TestWindow(const std::wstring& className, Receiver& receiver) : className_(className) {
        WNDCLASSW windowClass{};
        windowClass.lpfnWndProc = &ReceiverWindowProc;
        windowClass.hInstance = GetModuleHandleW(nullptr);
        windowClass.lpszClassName = className_.c_str();
        atom_ = RegisterClassW(&windowClass);
        window_ = CreateWindowExW(WS_EX_TOOLWINDOW, className_.c_str(), L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr,
                                  windowClass.hInstance, &receiver);
    }
    ~TestWindow() {
        if (window_ != nullptr)
            DestroyWindow(window_);
        if (atom_ != 0)
            UnregisterClassW(className_.c_str(), GetModuleHandleW(nullptr));
    }
    TestWindow(const TestWindow&) = delete;
    TestWindow& operator=(const TestWindow&) = delete;

    HWND handle() const { return window_; }

private:
    std::wstring className_;
    ATOM atom_ = 0;
    HWND window_ = nullptr;
};

// Runs the posted messages into the window procedure, as the tray's message loop does.
void DeliverPostedMessages(HWND window) {
    MSG message{};
    while (PeekMessageW(&message, window, 0, 0, PM_REMOVE)) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
}

// Replaces every step so a test can watch the order and break each one on its own.
struct RecordingSeams {
    std::vector<std::wstring> steps;
    std::vector<std::wstring> names;
    HWND lastWindow = nullptr;
    UINT lastMessage = 0;
    UINT message = 0x4CEu;
    HWND window = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1234));
    bool registerSucceeds = true;
    bool windowExists = true;
    bool allowSucceeds = true;
    bool postSucceeds = true;

    WakeSeams Make() {
        WakeSeams seams;
        seams.register_message = [this](const std::wstring& name) {
            steps.push_back(L"register");
            names.push_back(name);
            return registerSucceeds ? message : 0u;
        };
        seams.find_window = [this](const std::wstring& windowClass) {
            steps.push_back(L"find");
            names.push_back(windowClass);
            return windowExists ? window : nullptr;
        };
        seams.allow_message = [this](HWND target, UINT value) {
            steps.push_back(L"allow");
            lastWindow = target;
            lastMessage = value;
            return allowSucceeds;
        };
        seams.post_message = [this](HWND target, UINT value) {
            steps.push_back(L"post");
            lastWindow = target;
            lastMessage = value;
            return postSucceeds;
        };
        return seams;
    }
};

TEST(InstanceWakeTest, DefaultNamesAreTheTraysWindowClassAndMessageName) {
    // frontend/tray/tray.cpp: RegisterClassExA("CaptureEngineTray") and the tray's receiver registers
    // "CaptureEngine_OpenUi"; a rename there has to change these defaults with it.
    const WakeNames names;
    EXPECT_EQ(names.windowClass, L"CaptureEngineTray");
    EXPECT_EQ(names.messageName, L"CaptureEngine_OpenUi");
}

TEST(InstanceWakeTest, WakesTheNamedWindowAndTheMessageArrives) {
    const std::wstring className = UniqueName(L"CeInstanceWakeWindow");
    const std::wstring messageName = UniqueName(L"CeInstanceWakeMessage");
    Receiver receiver;
    receiver.message = RegisterWindowMessageW(messageName.c_str());
    ASSERT_NE(receiver.message, 0u) << "RegisterWindowMessageW failed: " << GetLastError();
    TestWindow window(className, receiver);
    ASSERT_NE(window.handle(), nullptr) << "CreateWindowExW failed: " << GetLastError();

    EXPECT_EQ(TryWakeRunningFrontend(WakeNames{className, messageName}), WakeResult::Woken);
    DeliverPostedMessages(window.handle());
    EXPECT_EQ(receiver.received, 1);
    EXPECT_EQ(receiver.lastMessage, receiver.message);
}

TEST(InstanceWakeTest, MissingWindowClassIsNotRunning) {
    const WakeNames names{UniqueName(L"CeInstanceWakeAbsent"), UniqueName(L"CeInstanceWakeAbsentMessage")};
    EXPECT_EQ(TryWakeRunningFrontend(names), WakeResult::NotRunning);
}

TEST(InstanceWakeTest, SeamsRunRegisterFindAllowPostInOrder) {
    RecordingSeams recorder;
    const WakeNames names{L"class", L"message"};
    EXPECT_EQ(TryWakeRunningFrontend(names, recorder.Make()), WakeResult::Woken);
    EXPECT_EQ(recorder.steps, (std::vector<std::wstring>{L"register", L"find", L"allow", L"post"}));
    EXPECT_EQ(recorder.names, (std::vector<std::wstring>{L"message", L"class"}));
    EXPECT_EQ(recorder.lastWindow, recorder.window);
    EXPECT_EQ(recorder.lastMessage, recorder.message);
}

TEST(InstanceWakeTest, EveryFailureIsAResultAndThePostDecides) {
    const WakeNames names{L"class", L"message"};
    {
        RecordingSeams recorder;
        recorder.registerSucceeds = false;
        EXPECT_EQ(TryWakeRunningFrontend(names, recorder.Make()), WakeResult::Failed);
        EXPECT_EQ(recorder.steps, (std::vector<std::wstring>{L"register"}));
    }
    {
        RecordingSeams recorder;
        recorder.windowExists = false;
        EXPECT_EQ(TryWakeRunningFrontend(names, recorder.Make()), WakeResult::NotRunning);
        EXPECT_EQ(recorder.steps, (std::vector<std::wstring>{L"register", L"find"}));
    }
    {
        RecordingSeams recorder;
        recorder.postSucceeds = false;
        EXPECT_EQ(TryWakeRunningFrontend(names, recorder.Make()), WakeResult::Failed);
        EXPECT_EQ(recorder.steps.size(), 4u) << "the allow step ran even though the post then failed";
    }
    {
        // UIPI refusing the filter change is advisory: the post below decides, exactly as on the real path.
        RecordingSeams recorder;
        recorder.allowSucceeds = false;
        EXPECT_EQ(TryWakeRunningFrontend(names, recorder.Make()), WakeResult::Woken);
    }
    {
        WakeSeams seams;
        seams.post_message = nullptr;
        EXPECT_EQ(TryWakeRunningFrontend(names, seams), WakeResult::Failed)
            << "an empty seam is a programming error, not a crash and not a Win32 call";
    }
}

}  // namespace
