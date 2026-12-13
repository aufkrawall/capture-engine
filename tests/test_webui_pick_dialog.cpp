// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The dialogs behind the page's Browse buttons (frontend/agent/agent_pick_dialog.h): the real shell dialog, on
// a desktop of its own, so nothing appears on the screen of the machine that runs the tests.

#include <gtest/gtest.h>

#include <windows.h>

#include <objbase.h>
#include <shobjidl.h>

#include <string>
#include <thread>

#include "frontend/agent/agent_pick_dialog.h"

namespace {

using ce::frontend::agent::PickTarget;

struct DialogRun {
    bool desktop = false;
    bool answered = false;
    bool seen = false;
    bool topmost = false;
    bool owned = false;
    bool owner_topmost = false;
    bool visible_owner = false;
    bool picks_folders = false;
    std::wstring chosen = L"unset";
    std::string why;
};

// Shows the dialog on a new desktop, reads its window the moment it is up and closes it through its own interface.
DialogRun RunOnPrivateDesktop(PickTarget target) {
    DialogRun run;
    std::thread thread([&run, target] {
        const std::wstring name = L"CE_PickDialogTest_" + std::to_wstring(GetCurrentProcessId());
        const HDESK desktop = CreateDesktopW(name.c_str(), nullptr, nullptr, 0, GENERIC_ALL, nullptr);
        if (desktop == nullptr)
            return;
        run.desktop = SetThreadDesktop(desktop) != FALSE && SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED));
        if (run.desktop) {
            run.answered = ce::frontend::agent::ShowPickDialog(
                target, std::wstring(), run.chosen, run.why, [&run](IFileDialog& dialog, HWND window) {
                    run.seen = true;
                    const HWND owner = GetWindow(window, GW_OWNER);
                    run.topmost = (GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
                    run.owned = owner != nullptr;
                    run.owner_topmost = (GetWindowLongPtrW(owner, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
                    run.visible_owner = IsWindowVisible(owner) != FALSE;
                    FILEOPENDIALOGOPTIONS picks = 0;
                    run.picks_folders = SUCCEEDED(dialog.GetOptions(&picks)) && (picks & FOS_PICKFOLDERS) != 0;
                    dialog.Close(HRESULT_FROM_WIN32(ERROR_CANCELLED));
                });
            CoUninitialize();
        }
    });
    thread.join();
    return run;
}

TEST(WebUiPickDialog, StandsInFrontOfEveryOrdinaryWindow) {
    // The browser keeps the foreground, so only the topmost band puts the dialog in front of it. Revert: showing it
    // without the topmost owner leaves it behind the browser window, where the first-run wizard looked dead.
    for (const PickTarget target : {PickTarget::Folder, PickTarget::Program, PickTarget::Dll}) {
        const DialogRun run = RunOnPrivateDesktop(target);
        if (!run.desktop)
            GTEST_SKIP() << "this session cannot create a desktop";
        ASSERT_TRUE(run.seen) << run.why;
        EXPECT_TRUE(run.topmost);
        EXPECT_TRUE(run.owned);
        EXPECT_TRUE(run.owner_topmost);
        EXPECT_TRUE(run.visible_owner) << "a hidden owner has no taskbar button";
        EXPECT_EQ(run.picks_folders, target == PickTarget::Folder);
        // Closed without a choice is the cancel answer, not an error.
        EXPECT_TRUE(run.answered) << run.why;
        EXPECT_TRUE(run.chosen.empty());
    }
}

}  // namespace
