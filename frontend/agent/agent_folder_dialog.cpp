// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/agent/agent_folder_dialog.h"

#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <cstdio>

namespace ce::frontend::agent {
namespace {

constexpr wchar_t kOwnerTitle[] = L"Choose a folder - Capture Engine";

template <typename T>
class ComRef {
public:
    ComRef() = default;
    ~ComRef() {
        if (pointer_)
            pointer_->Release();
    }
    ComRef(const ComRef&) = delete;
    ComRef& operator=(const ComRef&) = delete;
    T* operator->() const { return pointer_; }
    T* get() const { return pointer_; }
    T** Put() { return &pointer_; }

private:
    T* pointer_ = nullptr;
};

std::string HexResult(HRESULT result) {
    char text[16];
    snprintf(text, sizeof(text), "0x%08lx", static_cast<unsigned long>(result));
    return text;
}

// The middle of the monitor the person is working on, which is the one the browser window is on.
POINT WorkCenter() {
    MONITORINFO monitor = {};
    monitor.cbSize = sizeof(monitor);
    if (!GetMonitorInfoW(MonitorFromWindow(GetForegroundWindow(), MONITOR_DEFAULTTOPRIMARY), &monitor))
        return {};
    return {(monitor.rcWork.left + monitor.rcWork.right) / 2, (monitor.rcWork.top + monitor.rcWork.bottom) / 2};
}

// The topmost window the dialog belongs to. It has no size, so nothing of it is seen but its taskbar button.
class DialogOwner {
public:
    DialogOwner() {
        const POINT center = WorkCenter();
        window_ = CreateWindowExW(WS_EX_TOPMOST | WS_EX_APPWINDOW, L"STATIC", kOwnerTitle, WS_POPUP | WS_VISIBLE,
                                  center.x, center.y, 0, 0, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    }
    ~DialogOwner() {
        if (window_)
            DestroyWindow(window_);
    }
    DialogOwner(const DialogOwner&) = delete;
    DialogOwner& operator=(const DialogOwner&) = delete;
    HWND get() const { return window_; }

private:
    HWND window_ = nullptr;
};

// Asks for the foreground, and lets the taskbar button flash when Windows keeps it with the browser.
void BringForward(HWND window, HWND owner) {
    SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    if (SetForegroundWindow(window) || !owner)
        return;
    FLASHWINFO flash = {};
    flash.cbSize = sizeof(flash);
    flash.hwnd = owner;
    flash.dwFlags = FLASHW_TRAY | FLASHW_TIMERNOFG;
    FlashWindowEx(&flash);
}

// Hears from the dialog that its window is up, which is the first moment it has one to raise. Lives on the stack of the
// call that shows the dialog, so the reference count is not what ends it.
class ShownEvents final : public IFileDialogEvents {
public:
    ShownEvents(HWND owner, const FolderDialogShown& shown) : owner_(owner), shown_(shown) {}

    IFACEMETHODIMP QueryInterface(REFIID iid, void** object) override {
        if (!object)
            return E_POINTER;
        *object = nullptr;
        if (!IsEqualIID(iid, IID_IUnknown) && !IsEqualIID(iid, __uuidof(IFileDialogEvents)))
            return E_NOINTERFACE;
        *object = static_cast<IFileDialogEvents*>(this);
        return S_OK;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return 2; }
    IFACEMETHODIMP_(ULONG) Release() override { return 1; }

    IFACEMETHODIMP OnFolderChange(IFileDialog* dialog) override {
        if (raised_ || !dialog)
            return S_OK;
        ComRef<IOleWindow> site;
        HWND window = nullptr;
        if (FAILED(dialog->QueryInterface(__uuidof(IOleWindow), reinterpret_cast<void**>(site.Put()))) ||
            FAILED(site->GetWindow(&window)) || !window)
            return S_OK;
        raised_ = true;
        BringForward(window, owner_);
        if (shown_)
            shown_(*dialog, window);
        return S_OK;
    }
    IFACEMETHODIMP OnFileOk(IFileDialog*) override { return S_OK; }
    IFACEMETHODIMP OnFolderChanging(IFileDialog*, IShellItem*) override { return S_OK; }
    IFACEMETHODIMP OnSelectionChange(IFileDialog*) override { return S_OK; }
    IFACEMETHODIMP OnShareViolation(IFileDialog*, IShellItem*, FDE_SHAREVIOLATION_RESPONSE*) override { return S_OK; }
    IFACEMETHODIMP OnTypeChange(IFileDialog*) override { return S_OK; }
    IFACEMETHODIMP OnOverwrite(IFileDialog*, IShellItem*, FDE_OVERWRITE_RESPONSE*) override { return S_OK; }

private:
    HWND owner_;
    const FolderDialogShown& shown_;
    bool raised_ = false;
};

}  // namespace

bool ShowFolderDialog(const std::wstring& start, std::wstring& chosen, std::string& why,
                      const FolderDialogShown& shown) {
    chosen.clear();
    ComRef<IFileOpenDialog> dialog;
    HRESULT result = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dialog.Put()));
    if (FAILED(result)) {
        why = "The folder picker could not be created (" + HexResult(result) + ").";
        return false;
    }
    FILEOPENDIALOGOPTIONS flags = 0;
    if (FAILED(dialog->GetOptions(&flags))) {
        why = "The folder picker refused its own options.";
        return false;
    }
    // FOS_PICKFOLDERS is the whole point - the settings editor needs a folder, not a file - and FOS_FORCEFILESYSTEM
    // keeps a virtual folder out, because the answer has to be a path this build can open later.
    result = dialog->SetOptions(flags | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    if (FAILED(result)) {
        why = "The folder picker refused its settings (" + HexResult(result) + ").";
        return false;
    }
    if (!start.empty()) {
        ComRef<IShellItem> folder;
        if (SUCCEEDED(SHCreateItemFromParsingName(start.c_str(), nullptr, IID_PPV_ARGS(folder.Put()))))
            dialog->SetFolder(folder.get());
    }
    const DialogOwner owner;
    ShownEvents events(owner.get(), shown);
    DWORD cookie = 0;
    const bool advised = SUCCEEDED(dialog->Advise(&events, &cookie));
    result = dialog->Show(owner.get());
    if (advised)
        dialog->Unadvise(cookie);
    if (result == HRESULT_FROM_WIN32(ERROR_CANCELLED))
        return true;
    if (FAILED(result)) {
        why = "The folder picker failed (" + HexResult(result) + ").";
        return false;
    }
    ComRef<IShellItem> picked;
    if (FAILED(dialog->GetResult(picked.Put()))) {
        why = "The folder picker returned nothing.";
        return false;
    }
    PWSTR text = nullptr;
    if (FAILED(picked->GetDisplayName(SIGDN_FILESYSPATH, &text)) || text == nullptr) {
        why = "The folder picker returned no file system path.";
        return false;
    }
    chosen.assign(text);
    CoTaskMemFree(text);
    return true;
}

}  // namespace ce::frontend::agent
