// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/agent/agent_file_ops.h"

#include <objbase.h>
// shellapi.h carries the FOF_* values IFileOperation::SetOperationFlags takes; shobjidl.h declares the interface but
// does not bring those macros in.
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <algorithm>
#include <cstdio>
#include <utility>

namespace ce::frontend::agent {
namespace {

// One COM interface pointer for the duration of a call; nothing here is cached across calls.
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
    T** PutTyped() { return &pointer_; }

private:
    T* pointer_ = nullptr;
};

std::string HexResult(HRESULT result) {
    char text[16];
    snprintf(text, sizeof(text), "0x%08lx", static_cast<unsigned long>(result));
    return text;
}

// A short, stable sentence for the Windows code behind a failed file system call. The page shows it, so the code is
// always appended: "access denied" and "in use" need different actions from the person reading it.
std::string Win32Sentence(const char* what, DWORD code) {
    std::string sentence(what);
    switch (code) {
        case ERROR_ACCESS_DENIED:
            sentence += ": Windows denied access.";
            break;
        case ERROR_SHARING_VIOLATION:
            sentence += ": another program is using it.";
            break;
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
            sentence += ": it no longer exists.";
            break;
        case ERROR_ALREADY_EXISTS:
        case ERROR_FILE_EXISTS:
            sentence += ": something with that name already exists.";
            break;
        case ERROR_NOT_SAME_DEVICE:
            sentence += ": it cannot move to another volume.";
            break;
        default:
            sentence += ".";
            break;
    }
    return sentence + " (Win32 " + std::to_string(code) + ")";
}

// The content type the page needs to decide how to show what was opened. It is taken from the extension because the
// bytes never leave this process: sniffing them here would be a second read of a file the tray is about to read.
std::string ContentTypeFor(const std::wstring& path) {
    const size_t dot = path.rfind(L'.');
    if (dot == std::wstring::npos || dot + 1 >= path.size())
        return "application/octet-stream";
    std::wstring extension = path.substr(dot + 1);
    for (wchar_t& character : extension) {
        if (character >= L'A' && character <= L'Z')
            character = static_cast<wchar_t>(character - L'A' + L'a');
    }
    if (extension == L"png")
        return "image/png";
    if (extension == L"jpg" || extension == L"jpeg")
        return "image/jpeg";
    if (extension == L"webp")
        return "image/webp";
    if (extension == L"bmp")
        return "image/bmp";
    if (extension == L"gif")
        return "image/gif";
    if (extension == L"avif")
        return "image/avif";
    if (extension == L"mp4")
        return "video/mp4";
    if (extension == L"mkv")
        return "video/x-matroska";
    if (extension == L"webm")
        return "video/webm";
    if (extension == L"mov")
        return "video/quicktime";
    if (extension == L"avi")
        return "video/x-msvideo";
    if (extension == L"wav")
        return "audio/wav";
    if (extension == L"flac")
        return "audio/flac";
    if (extension == L"mp3")
        return "audio/mpeg";
    if (extension == L"ogg")
        return "audio/ogg";
    if (extension == L"json")
        return "application/json";
    if (extension == L"ini" || extension == L"txt" || extension == L"log")
        return "text/plain; charset=utf-8";
    return "application/octet-stream";
}

// One entry of a listed folder. The wire carries it as a single string, "name|size|D" or "name|size|F", because the
// protocol has one string per entry and a fixed number of fields, and "|" is a character Windows forbids in a name -
// so the record cannot be ambiguous for a name that exists on this platform.
struct FolderEntry {
    std::wstring name;
    uint64_t size_bytes = 0;
    bool is_folder = false;
    int64_t modified_unix_ms = 0;
};

bool CompareEntries(const FolderEntry& left, const FolderEntry& right) {
    // The order has to be the page's order, not the file system's: a page asks for a cursor and expects the entries it
    // has not seen yet, which only holds if two listings of the same folder agree.
    return CompareStringOrdinal(left.name.data(), static_cast<int>(left.name.size()), right.name.data(),
                                static_cast<int>(right.name.size()), TRUE) == CSTR_LESS_THAN;
}

bool EnumerateFolder(const std::wstring& folder, std::vector<FolderEntry>& entries, DWORD& win32) {
    entries.clear();
    std::wstring pattern = folder;
    if (!pattern.empty() && pattern.back() != L'\\')
        pattern.push_back(L'\\');
    pattern.push_back(L'*');
    WIN32_FIND_DATAW data = {};
    const HANDLE search = FindFirstFileW(pattern.data(), &data);
    if (search == INVALID_HANDLE_VALUE) {
        win32 = GetLastError();
        return false;
    }
    bool ok = true;
    do {
        const std::wstring_view name(data.cFileName);
        if (name == L"." || name == L"..")
            continue;
        FolderEntry entry;
        entry.name.assign(name);
        entry.is_folder = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        entry.size_bytes = entry.is_folder ? 0
                                           : (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
        entry.modified_unix_ms = FiletimeToUnixMs(data.ftLastWriteTime);
        entries.push_back(std::move(entry));
    } while (FindNextFileW(search, &data) != FALSE);
    // ERROR_NO_MORE_FILES is how the enumeration ends; anything else means the list would be short.
    const DWORD last = GetLastError();
    if (last != ERROR_NO_MORE_FILES) {
        win32 = last;
        ok = false;
    }
    FindClose(search);
    if (!ok)
        return false;
    std::sort(entries.begin(), entries.end(), CompareEntries);
    return true;
}

// Moves one item to the person's Recycle Bin through the shell, which is what records the undo entry that makes the
// action reversible. The agent is the desktop user, so the bin belongs to the person who asked.
bool RecycleThroughShell(const std::wstring& path, std::string& why) {
    ComRef<IFileOperation> operation;
    HRESULT result = CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(operation.PutTyped()));
    if (FAILED(result)) {
        why = "The shell's file operation could not be created (" + HexResult(result) + ").";
        return false;
    }
    // FOFX_RECYCLEONDELETE is what chooses the Recycle Bin. FOF_ALLOWUNDO on its own only tells the shell the delete
    // may be undone and leaves the destination to the item's settings, which is not the same promise. The flags that
    // keep the shell quiet are named one by one, because FOF_NO_UI is the combination SHFileOperation is given and
    // IFileOperation reads its own set: FOF_SILENT, FOF_NOCONFIRMATION and FOF_NOERRORUI together are what "no UI"
    // means here.
    result = operation->SetOperationFlags(FOF_ALLOWUNDO | FOFX_RECYCLEONDELETE | FOF_SILENT | FOF_NOCONFIRMATION |
                                          FOF_NOERRORUI);
    if (FAILED(result)) {
        why = "The shell refused the recycle options (" + HexResult(result) + ").";
        return false;
    }
    ComRef<IShellItem> item;
    result = SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(item.PutTyped()));
    if (FAILED(result)) {
        why = "The shell could not name the item (" + HexResult(result) + ").";
        return false;
    }
    result = operation->DeleteItem(item.get(), nullptr);
    if (FAILED(result)) {
        why = "The shell refused to queue the item (" + HexResult(result) + ").";
        return false;
    }
    result = operation->PerformOperations();
    if (FAILED(result)) {
        why = "The shell could not recycle the item (" + HexResult(result) + ").";
        return false;
    }
    BOOL aborted = FALSE;
    if (FAILED(operation->GetAnyOperationsAborted(&aborted)) || aborted) {
        why = "The item was not recycled.";
        return false;
    }
    return true;
}

bool RevealInExplorer(const std::wstring& path, std::string& why) {
    PIDLIST_ABSOLUTE item = nullptr;
    SFGAOF attributes = 0;
    const HRESULT parsed = SHParseDisplayName(path.c_str(), nullptr, &item, 0, &attributes);
    if (FAILED(parsed) || item == nullptr) {
        why = "Explorer could not be given the item (" + HexResult(parsed) + ").";
        return false;
    }
    const HRESULT shown = SHOpenFolderAndSelectItems(item, 0, nullptr, 0);
    CoTaskMemFree(item);
    if (FAILED(shown)) {
        why = "Explorer refused to show the item (" + HexResult(shown) + ").";
        return false;
    }
    return true;
}

// True when the canonical path names a Windows shortcut. A shortcut is a file whose content is a path, and the shell -
// not this process - resolves it to that path before the program it names ever sees a file: an admitted folder's own
// .lnk could therefore hand a program something outside the roots, which is the one thing the admission exists to
// prevent. The extension is what the shell dispatches on, so the extension is the whole test; folding it is done by
// hand because the shell's own comparison is one more policy to keep in step and the alphabet is ASCII.
bool IsShortcut(const std::wstring& path) {
    const size_t separator = path.find_last_of(L'\\');
    const size_t dot = path.rfind(L'.');
    if (dot == std::wstring::npos || dot + 1 >= path.size() || (separator != std::wstring::npos && dot < separator))
        return false;
    std::wstring extension = path.substr(dot);
    for (wchar_t& character : extension) {
        if (character >= L'A' && character <= L'Z')
            character = static_cast<wchar_t>(character - L'A' + L'a');
    }
    return extension == L".lnk";
}

// Hands one file to the program Windows associates with it, which is what a double-click in Explorer does and what the
// page's "Open in your player" asks for. ShellExecuteExW rather than ShellExecuteW: the Ex form documents its failure as
// FALSE plus GetLastError, where ShellExecuteW answers a bare SE_ERR_* value and leaves the thread's last error
// undefined. SEE_MASK_FLAG_NO_UI keeps the shell from putting an error box in front of the person; the page shows the
// sentence instead. The agent is the desktop user, so the program starts in the person's own session and with their own
// associations.
bool OpenWithShellAssociation(const std::wstring& path, std::string& why) {
    SHELLEXECUTEINFOW info = {};
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_FLAG_NO_UI;
    info.lpVerb = L"open";
    info.lpFile = path.c_str();
    info.nShow = SW_SHOWNORMAL;
    if (ShellExecuteExW(&info) != FALSE)
        return true;
    const DWORD error = GetLastError();
    why = "Windows could not open the file with the program it is associated with (Win32 " + std::to_string(error) +
          ").";
    return false;
}

bool PickFolderWithDialog(const std::wstring& start, std::wstring& chosen, std::string& why) {
    chosen.clear();
    ComRef<IFileOpenDialog> dialog;
    HRESULT result =
        CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dialog.PutTyped()));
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
        if (SUCCEEDED(SHCreateItemFromParsingName(start.c_str(), nullptr, IID_PPV_ARGS(folder.PutTyped())))) {
            // A start folder the person moved away is no reason to fail the pick: the dialog simply opens where it
            // would have opened on its own.
            dialog->SetFolder(folder.get());
        }
    }
    // The dialog is shown with no owner window: the tray may be another process at another integrity level, and the
    // agent is the desktop user, so its own top-level window is the only owner that is guaranteed reachable.
    result = dialog->Show(nullptr);
    if (result == HRESULT_FROM_WIN32(ERROR_CANCELLED))
        return true;
    if (FAILED(result)) {
        why = "The folder picker failed (" + HexResult(result) + ").";
        return false;
    }
    ComRef<IShellItem> picked;
    if (FAILED(dialog->GetResult(picked.PutTyped()))) {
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

bool HasArguments(const AgentFrame& request, size_t fields, size_t strings) {
    return request.fields.size() >= fields && request.strings.size() >= strings;
}

}  // namespace

AgentFileOpsOptions AgentFileOpsDefaults(AgentRoots roots) {
    AgentFileOpsOptions options;
    options.roots = std::move(roots);
    options.recycle = RecycleThroughShell;
    options.reveal = RevealInExplorer;
    options.open_external = OpenWithShellAssociation;
    options.pick_folder = PickFolderWithDialog;
    return options;
}

AgentFileOps::AgentFileOps(AgentFileOpsOptions options) : options_(std::move(options)) {
    // The folder dialog and IFileOperation both need an apartment, and the dialog needs it on the thread that shows it:
    // the agent's session loop is single threaded, so initializing here covers every op and every injected double.
    const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    com_initialized_ = SUCCEEDED(init);
}

AgentFileOps::~AgentFileOps() {
    // The leases close before the apartment does: a handle is not a COM object, but keeping the order fixed means the
    // teardown reads the same way in every session.
    leases_.clear();
    if (com_initialized_)
        CoUninitialize();
}

void AgentFileOps::Install(AgentService& service) {
    service.SetHandler(AgentOp::OpenForRead, [this](const AgentFrame& request) { return OpenForRead(request); });
    service.SetHandler(AgentOp::ListFolder, [this](const AgentFrame& request) { return ListFolder(request); });
    service.SetHandler(AgentOp::Rename, [this](const AgentFrame& request) { return Rename(request); });
    service.SetHandler(AgentOp::Recycle, [this](const AgentFrame& request) { return Recycle(request); });
    service.SetHandler(AgentOp::Reveal, [this](const AgentFrame& request) { return Reveal(request); });
    service.SetHandler(AgentOp::OpenExternal, [this](const AgentFrame& request) { return OpenExternal(request); });
    service.SetHandler(AgentOp::PickFolder, [this](const AgentFrame& request) { return PickFolder(request); });
}

struct AgentFileOps::FolderWalk {
    std::wstring folder;
    std::vector<FolderEntry> entries;
};

AgentFrame AgentFileOps::Reply(const AgentFrame& request, std::vector<int64_t> fields,
                              std::vector<std::string> strings) const {
    AgentFrame reply;
    reply.request_id = request.request_id;
    reply.op = request.op;
    reply.status = AgentStatus::Ok;
    reply.fields = std::move(fields);
    reply.strings = std::move(strings);
    return reply;
}

void AgentFileOps::LogRefusal(const AgentFrame& request, const char* reason, DWORD win32) {
    if (!options_.log)
        return;
    const std::string op = AgentOpName(static_cast<uint16_t>(request.op));
    std::string value(reason);
    if (win32 != 0)
        value += " (Win32 " + std::to_string(win32) + ")";
    // The gate's heartbeat is measured on the clock it is handed, and the agent keeps no clock of its own here:
    // GetTickCount64 is monotonic milliseconds since boot, which is exactly the only property the gate needs. Without
    // it the elapsed time was always zero and a refused op logged once per reason for the whole session.
    const auto verdict = refusal_gate_.Observe(op + "/" + reason, value, static_cast<int64_t>(GetTickCount64()));
    if (!verdict)
        return;
    options_.log(1, "op " + op + " refused: " + value + ::ce::frontend::SuppressedNote(verdict.suppressed));
}

AgentFrame AgentFileOps::Refuse(const AgentFrame& request, const AgentPathAnswer& answer) {
    std::string sentence = AgentPathRefusalSentence(answer.refusal);
    if (answer.win32 != 0)
        sentence += " (Win32 " + std::to_string(answer.win32) + ")";
    LogRefusal(request, AgentPathRefusalName(answer.refusal), answer.win32);
    return MakeAgentRefusal(HeaderOf(request), AgentStatus::Refused, sentence,
                            answer.missing() ? AgentRefusalCode::NotFound : AgentRefusalCode::None);
}

AgentFrame AgentFileOps::Refuse(const AgentFrame& request, const char* reason, std::string sentence) {
    LogRefusal(request, reason, 0);
    return MakeAgentRefusal(HeaderOf(request), AgentStatus::Refused, sentence);
}

AgentFrame AgentFileOps::OpenForRead(const AgentFrame& request) {
    if (!HasArguments(request, 1, 1))
        return Refuse(request, "shape", "The request did not carry the path this operation needs.");
    // There are no open flags in this build, and an op that quietly ignored one would be answering a request it did
    // not perform.
    if (request.fields[0] != 0)
        return Refuse(request, "flags", "This build has no open flags; 0 is the only value it performs.");
    AgentPathAnswer answer = AdmitExistingPath(options_.roots, request.strings[0], AgentPathKind::File);
    if (!answer.ok())
        return Refuse(request, answer);
    std::string canonical;
    if (!WideToUtf8(answer.canonical, canonical))
        return Refuse(request, "encode", "The opened path could not be described to the page.");
    // The handle value is the answer to the open, so it is leased before it is sent: the tray duplicates it out of this
    // process on its next step, and the oldest lease is dropped only when four newer ones exist, which is long after
    // that duplicate happened.
    while (leases_.size() >= kMaxOpenFileLeases)
        leases_.erase(leases_.begin());
    leases_.push_back(std::move(answer.handle));
    return Reply(request, {leases_.back().WireValue(), answer.last_write_unix_ms},
                 {std::move(canonical), ContentTypeFor(answer.canonical)});
}

AgentFrame AgentFileOps::ListFolder(const AgentFrame& request) {
    if (!HasArguments(request, 2, 1))
        return Refuse(request, "shape", "The request did not carry the page this operation needs.");
    const int64_t cursor = request.fields[0];
    const int64_t page_size = request.fields[1];
    if (cursor < 0)
        return Refuse(request, "cursor", "A page cursor is never negative.");
    if (page_size < 1 || page_size > kMaxFolderPageEntries)
        return Refuse(request, "page_size",
                      "A page holds between 1 and " + std::to_string(kMaxFolderPageEntries) + " entries.");
    AgentPathAnswer answer = AdmitExistingPath(options_.roots, request.strings[0], AgentPathKind::Folder);
    if (!answer.ok())
        return Refuse(request, answer);
    if (cursor == 0 || !walk_ || walk_->folder != answer.canonical) {
        auto walk = std::make_unique<FolderWalk>();
        walk->folder = answer.canonical;
        DWORD win32 = 0;
        if (!EnumerateFolder(answer.canonical, walk->entries, win32))
            return Refuse(request, "enumerate", Win32Sentence("The folder could not be read", win32));
        walk_ = std::move(walk);
    }
    const std::vector<FolderEntry>& entries = walk_->entries;
    std::string folder;
    if (!WideToUtf8(answer.canonical, folder))
        return Refuse(request, "encode", "The folder could not be described to the page.");
    // A cursor past the last entry answers an empty last page rather than an error: the folder shrank between two
    // requests, which is not a failure and not something to clamp into a shorter page the page cannot detect.
    const size_t begin = static_cast<size_t>(cursor) < entries.size() ? static_cast<size_t>(cursor) : entries.size();
    const size_t want = static_cast<size_t>(page_size);
    std::vector<std::string> strings;
    strings.push_back(std::move(folder));
    // Every entry the page looks at moves the cursor, including one it cannot carry: a name that is not UTF-8 or that
    // holds the record's own separator is left out of the page, and refusing the page would hide every other name in
    // the folder along with it. Windows forbids "|" in a name, so the second case is the one that keeps the record
    // unambiguous if a provider ever returns one.
    size_t next = begin;
    while (next < entries.size() && strings.size() - 1 < want) {
        const FolderEntry& entry = entries[next];
        ++next;
        AgentListEntry record;
        if (!WideToUtf8(entry.name, record.name) || record.name.find('|') != std::string::npos)
            continue;
        record.size = entry.size_bytes;
        record.file = !entry.is_folder;
        record.modified_unix_ms = entry.modified_unix_ms;
        strings.push_back(FormatListEntryRecord(record));
    }
    const size_t count = strings.size() - 1;
    const bool more = next < entries.size();
    if (!more)
        walk_.reset();  // the walk is over; `entries` is not read below
    return Reply(request, {more ? static_cast<int64_t>(next) : 0, static_cast<int64_t>(count), more ? 1 : 0},
                 std::move(strings));
}

AgentFrame AgentFileOps::Rename(const AgentFrame& request) {
    if (!HasArguments(request, 0, 2))
        return Refuse(request, "shape", "The request did not carry the two paths this operation needs.");
    AgentPathAnswer from = AdmitExistingPath(options_.roots, request.strings[0], AgentPathKind::Any);
    if (!from.ok())
        return Refuse(request, from);
    AgentPathAnswer to = AdmitNewPath(options_.roots, request.strings[1]);
    if (!to.ok())
        return Refuse(request, to);
    // The handle is closed before the rename: a rename needs no open handle, and holding one while the kernel checks
    // the target would only add a reason for Windows to refuse.
    from.handle.Reset();
    // No MOVEFILE_COPY_ALLOWED on purpose: a move across volumes would become an unbounded copy the page did not ask
    // for, so that case is refused with the code instead.
    if (!MoveFileExW(from.canonical.c_str(), to.canonical.c_str(), 0))
        return Refuse(request, "rename", Win32Sentence("The item could not be renamed", GetLastError()));
    std::string canonical;
    if (!WideToUtf8(to.canonical, canonical))
        return Refuse(request, "encode", "The new path could not be described to the page.");
    return Reply(request, {}, {std::move(canonical)});
}

AgentFrame AgentFileOps::Recycle(const AgentFrame& request) {
    if (!HasArguments(request, 0, 1))
        return Refuse(request, "shape", "The request did not carry the path this operation needs.");
    AgentPathAnswer answer = AdmitExistingPath(options_.roots, request.strings[0], AgentPathKind::Any);
    if (!answer.ok())
        return Refuse(request, answer);
    if (!options_.recycle)
        return Refuse(request, "no_recycle", "This build cannot move an item to the Recycle Bin.");
    // The size is read before the shell acts, because after a successful recycle there is nothing left to measure.
    const uint64_t size_bytes = answer.size_bytes;
    std::string canonical;
    if (!WideToUtf8(answer.canonical, canonical))
        return Refuse(request, "encode", "The path could not be described to the page.");
    // The item is closed first: the shell moves the file, and an open handle - even one that shares delete - is a
    // reason for a shell delete to be refused on some providers.
    answer.handle.Reset();
    std::string why;
    if (!options_.recycle(answer.canonical, why))
        return Refuse(request, "recycle", why.empty() ? "The item could not be moved to the Recycle Bin." : why);
    return Reply(request, {static_cast<int64_t>(size_bytes)}, {std::move(canonical)});
}

AgentFrame AgentFileOps::Reveal(const AgentFrame& request) {
    if (!HasArguments(request, 0, 1))
        return Refuse(request, "shape", "The request did not carry the path this operation needs.");
    AgentPathAnswer answer = AdmitExistingPath(options_.roots, request.strings[0], AgentPathKind::Any);
    if (!answer.ok())
        return Refuse(request, answer);
    if (!options_.reveal)
        return Refuse(request, "no_reveal", "This build cannot show an item in Explorer.");
    std::string canonical;
    if (!WideToUtf8(answer.canonical, canonical))
        return Refuse(request, "encode", "The path could not be described to the page.");
    answer.handle.Reset();
    std::string why;
    if (!options_.reveal(answer.canonical, why))
        return Refuse(request, "reveal", why.empty() ? "Explorer could not be asked to show the item." : why);
    return Reply(request, {}, {std::move(canonical)});
}

AgentFrame AgentFileOps::OpenExternal(const AgentFrame& request) {
    if (!HasArguments(request, 0, 1))
        return Refuse(request, "shape", "The request did not carry the path this operation needs.");
    // A file, opened for reading: "Open in your player" names a recording, and a folder handed to the shell would open an
    // Explorer window the page never offered.
    AgentPathAnswer answer = AdmitExistingPath(options_.roots, request.strings[0], AgentPathKind::File);
    if (!answer.ok())
        return Refuse(request, answer);
    if (!options_.open_external)
        return Refuse(request, "no_open", "This build cannot open a file with the program it is associated with.");
    // A shortcut is refused rather than followed: the shell would resolve it to whatever it names, and that file was
    // never admitted here. The page's own button only ever names a recording, so nothing a person presses is lost.
    if (IsShortcut(answer.canonical))
        return Refuse(request, "open_shortcut",
                      "A shortcut cannot be opened here: it could point outside the folders this build may open.");
    std::string canonical;
    if (!WideToUtf8(answer.canonical, canonical))
        return Refuse(request, "encode", "The path could not be described to the page.");
    // The handle is closed first: the program the shell starts opens the file for itself, and an open handle of ours -
    // even one that shares read, write and delete - is a reason for a player's own open to be refused.
    answer.handle.Reset();
    std::string why;
    if (!options_.open_external(answer.canonical, why))
        return Refuse(request, "open", why.empty() ? "Windows could not open the file." : why);
    return Reply(request, {}, {std::move(canonical)});
}

AgentFrame AgentFileOps::PickFolder(const AgentFrame& request) {
    if (!HasArguments(request, 1, 1))
        return Refuse(request, "shape", "The request did not carry the start folder this operation needs.");
    if (request.fields[0] != 0)
        return Refuse(request, "flags", "This build has no picker flags; 0 is the only value it performs.");
    std::wstring start;
    if (!request.strings[0].empty()) {
        // The start folder came off the wire, so it is admitted like any other path: it decides where the dialog
        // opens, and an unadmitted one could point the person at a folder this build must not offer.
        AgentPathAnswer answer = AdmitExistingPath(options_.roots, request.strings[0], AgentPathKind::Folder);
        if (!answer.ok())
            return Refuse(request, answer);
        start = answer.canonical;
    }
    if (!options_.pick_folder)
        return Refuse(request, "no_picker", "This build has no folder picker.");
    std::wstring chosen;
    std::string why;
    if (!options_.pick_folder(start, chosen, why))
        return Refuse(request, "picker", why.empty() ? "The folder picker could not be opened." : why);
    // The person cancelled. An empty string is this op's documented answer, which is why its reply shape allows one.
    if (chosen.empty())
        return Reply(request, {}, {std::string()});
    // What the person chose is not root-confined - the roots come from the settings and this op exists to change them -
    // but it is canonicalized, so the page is handed the folder and never a link that could be repointed later.
    AgentPathAnswer picked = ResolvePickedFolder(chosen);
    if (!picked.ok())
        return Refuse(request, picked);
    std::string canonical;
    if (!WideToUtf8(picked.canonical, canonical))
        return Refuse(request, "encode", "The chosen folder could not be described to the page.");
    return Reply(request, {}, {std::move(canonical)});
}

}  // namespace ce::frontend::agent
