// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The folder and program dialogs the web page's Browse buttons open (pick_folder, agent_file_ops.h).
//
// The button is pressed in a browser, so the browser has the foreground, and Windows does not let this background
// process take it: a plain dialog opens behind the browser window, where nobody finds it. The dialog is therefore owned
// by a topmost window on the monitor the person is looking at, which puts it in front of every ordinary window without
// needing the foreground. The owner is also what gives it a taskbar button.

#include <windows.h>

#include <functional>
#include <string>

struct IFileDialog;

namespace ce::frontend::agent {

// Runs once while the dialog is on screen, after it was raised: the dialog object and its window.
using PickDialogShown = std::function<void(IFileDialog& dialog, HWND window)>;

enum class PickTarget {
    Folder,
    Program,  // an existing *.exe file
    Dll,      // an existing *.dll file
};

// Shows the dialog and waits for the person. `start` may be empty, and a start folder that cannot be opened only means
// that the dialog opens where it would have opened on its own. True with an empty `chosen` is a cancelled dialog; false
// with a `why` is a dialog that could not be shown. The calling thread needs a single-threaded apartment.
bool ShowPickDialog(PickTarget target, const std::wstring& start, std::wstring& chosen, std::string& why,
                    const PickDialogShown& shown = {});

}  // namespace ce::frontend::agent
