// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/agent/agent_pick_dialog.h"

#include <objbase.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <cstdio>

namespace ce::frontend::agent {
namespace {

// Windows remembers where a dialog was last used by this id, so the program dialog opens in the games' folder again and
// the folder dialog where the last folder was chosen.
constexpr GUID kFolderDialogId = {0x5e1c1c0b, 0x2c0f, 0x4d5d, {0x9c, 0x5b, 0x70, 0x0e, 0x6d, 0x4a, 0x1f, 0x01}};
constexpr GUID kProgramDialogId = {0x5e1c1c0b, 0x2c0f, 0x4d5d, {0x9c, 0x5b, 0x70, 0x0e, 0x6d, 0x4a, 0x1f, 0x02}};
constexpr GUID kDllDialogId = {0x5e1c1c0b, 0x2c0f, 0x4d5d, {0x9c, 0x5b, 0x70, 0x0e, 0x6d, 0x4a, 0x1f, 0x03}};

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
    explicit DialogOwner(const wchar_t* title) {
        const POINT center = WorkCenter();
        window_ = CreateWindowExW(WS_EX_TOPMOST | WS_EX_APPWINDOW, L"STATIC", title, WS_POPUP | WS_VISIBLE,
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
    ShownEvents(HWND owner, const PickDialogShown& shown) : owner_(owner), shown_(shown) {}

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
    const PickDialogShown& shown_;
    bool raised_ = false;
};

}  // namespace

bool ShowPickDialog(PickTarget target, const std::wstring& start, std::wstring& chosen, std::string& why,
                    const PickDialogShown& shown) {
    const bool file_pick = target != PickTarget::Folder;
    chosen.clear();
    ComRef<IFileOpenDialog> dialog;
    HRESULT result = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dialog.Put()));
    if (FAILED(result)) {
        why = "The file dialog could not be created (" + HexResult(result) + ").";
        return false;
    }
    // SetClientGuid must be called immediately after creation, before options or folders are configured,
    // so Windows binds and persists per-dialog state (last-visited folder, window size/position).
    const GUID& guid = target == PickTarget::Program ? kProgramDialogId
                       : target == PickTarget::Dll   ? kDllDialogId
                                                     : kFolderDialogId;
    (void)dialog->SetClientGuid(guid);
    FILEOPENDIALOGOPTIONS flags = 0;
    if (FAILED(dialog->GetOptions(&flags))) {
        why = "The file dialog refused its own options.";
        return false;
    }
    // FOS_FORCEFILESYSTEM keeps a virtual folder out, because the answer has to be a path this build can open later.
    result = dialog->SetOptions(flags | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST |
                                (file_pick ? FOS_FILEMUSTEXIST : FOS_PICKFOLDERS));
    if (FAILED(result)) {
        why = "The file dialog refused its settings (" + HexResult(result) + ").";
        return false;
    }
    if (target == PickTarget::Program) {
        const COMDLG_FILTERSPEC programs[] = {{L"Programs", L"*.exe"}};
        dialog->SetFileTypes(1, programs);
        dialog->SetTitle(L"Choose the game's program");
    } else if (target == PickTarget::Dll) {
        const COMDLG_FILTERSPEC dlls[] = {{L"DLL files", L"*.dll"}, {L"All files", L"*.*"}};
        dialog->SetFileTypes(2, dlls);
        dialog->SetTitle(L"Choose a DLL file");
    }
    if (!start.empty()) {
        ComRef<IShellItem> folder;
        if (SUCCEEDED(SHCreateItemFromParsingName(start.c_str(), nullptr, IID_PPV_ARGS(folder.Put()))))
            dialog->SetFolder(folder.get());
    }
    const wchar_t* owner_title = target == PickTarget::Program ? L"Choose the game's program - Capture Engine"
                                 : target == PickTarget::Dll   ? L"Choose a DLL file - Capture Engine"
                                                               : L"Choose a folder - Capture Engine";
    const DialogOwner owner(owner_title);
    ShownEvents events(owner.get(), shown);
    DWORD cookie = 0;
    const bool advised = SUCCEEDED(dialog->Advise(&events, &cookie));
    result = dialog->Show(owner.get());
    if (advised)
        dialog->Unadvise(cookie);
    if (result == HRESULT_FROM_WIN32(ERROR_CANCELLED))
        return true;
    if (FAILED(result)) {
        why = "The file dialog failed (" + HexResult(result) + ").";
        return false;
    }
    ComRef<IShellItem> picked;
    if (FAILED(dialog->GetResult(picked.Put()))) {
        why = "The file dialog returned nothing.";
        return false;
    }
    PWSTR text = nullptr;
    if (FAILED(picked->GetDisplayName(SIGDN_FILESYSPATH, &text)) || text == nullptr) {
        why = "The file dialog returned no file system path.";
        return false;
    }
    chosen.assign(text);
    CoTaskMemFree(text);
    return true;
}

}  // namespace ce::frontend::agent
