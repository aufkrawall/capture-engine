// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/agent/agent_paths.h"

#include <algorithm>
#include <mutex>
#include <utility>

namespace ce::frontend::agent {
namespace {

// The share mode every open uses. The agent only ever inspects a target, and a person must never be stopped from
// editing or deleting their own file because a preview is being read: a handle without FILE_SHARE_DELETE would make
// the shell's own delete fail with "the file is in use by another program".
constexpr DWORD kShareEverything = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

// A Win32 path is at most 32767 UTF-16 units, minus the terminator. A longer one is refused before any conversion,
// because a path the file system cannot address is a request this build cannot answer.
constexpr size_t kMaxPathUnits = 32767;

// 100-nanosecond ticks between 1601-01-01 (FILETIME's epoch) and 1970-01-01 (Unix milliseconds' epoch).
constexpr uint64_t kFiletimeToUnixEpoch = 116444736000000000ull;

// The device names Win32 resolves before it looks at the file system: a request for "CON" or "NUL" in any folder
// reaches a device, not a file, so it is refused rather than passed on.
constexpr std::wstring_view kReservedDeviceNames[] = {L"CON", L"PRN", L"AUX", L"NUL", L"CONIN$", L"CONOUT$"};

bool IsAsciiLetter(wchar_t character) {
    return (character >= L'a' && character <= L'z') || (character >= L'A' && character <= L'Z');
}

// Compares without regard to case, because Win32 resolves "nul" and "NUL" to the same device.
bool EqualsIgnoringCase(std::wstring_view left, std::wstring_view right) {
    if (left.size() != right.size())
        return false;
    return CompareStringOrdinal(left.data(), static_cast<int>(left.size()), right.data(),
                                static_cast<int>(right.size()), TRUE) == CSTR_EQUAL;
}

// True for a name that is a device prefix followed by one digit, which Win32 also resolves to a device.
bool IsNumberedDevice(std::wstring_view stem, std::wstring_view prefix) {
    if (stem.size() != prefix.size() + 1 || !EqualsIgnoringCase(stem.substr(0, prefix.size()), prefix))
        return false;
    return stem.back() >= L'1' && stem.back() <= L'9';
}

// COM1..COM9 and LPT1..LPT9, which Win32 also resolves to devices, plus the fixed names above. A name with an
// extension is the same device, so "NUL.txt" is refused too.
bool IsReservedDeviceName(std::wstring_view component) {
    std::wstring_view stem = component;
    const size_t dot = stem.find(L'.');
    if (dot != std::wstring_view::npos)
        stem = stem.substr(0, dot);
    for (const std::wstring_view name : kReservedDeviceNames) {
        if (EqualsIgnoringCase(stem, name))
            return true;
    }
    return IsNumberedDevice(stem, L"COM") || IsNumberedDevice(stem, L"LPT");
}

// Joins a canonical folder and one plain name. A drive root already ends in its separator, so joining "C:\" and
// "a.txt" must not produce "C:\\a.txt".
std::wstring JoinPath(std::wstring_view folder, std::wstring_view leaf) {
    std::wstring joined(folder);
    if (!joined.empty() && joined.back() != L'\\')
        joined.push_back(L'\\');
    joined.append(leaf);
    return joined;
}

// Asks the handle which path it names. GetFinalPathNameByHandleW normalizes what it reports, so "PROGRA~1" becomes
// its long form and a junction anywhere along the way is already resolved here: this number, not the caller's
// spelling, is what the roots are compared with.
AgentPathRefusal CanonicalForHandle(HANDLE handle, std::wstring& canonical, DWORD& win32) {
    constexpr DWORD kFlags = FILE_NAME_NORMALIZED | VOLUME_NAME_DOS;
    std::wstring buffer;
    bool sized = false;
    for (int attempt = 0; attempt < 2 && !sized; ++attempt) {
        const DWORD needed = GetFinalPathNameByHandleW(handle, nullptr, 0, kFlags);
        if (needed == 0) {
            win32 = GetLastError();
            return AgentPathRefusal::NoCanonicalName;
        }
        buffer.assign(needed, L'\0');
        const DWORD written = GetFinalPathNameByHandleW(handle, buffer.data(), needed, kFlags);
        if (written == 0) {
            win32 = GetLastError();
            return AgentPathRefusal::NoCanonicalName;
        }
        // The count excludes the terminator when the call fits, so a value below the capacity is the whole path. If
        // it does not fit the call reports the larger size and the next attempt asks for that much.
        if (written < needed) {
            buffer.resize(written);
            sized = true;
        }
    }
    if (!sized) {
        win32 = ERROR_BUFFER_OVERFLOW;
        return AgentPathRefusal::NoCanonicalName;
    }
    // "\\?\" is the object-manager spelling of an ordinary path and "\\?\UNC\server\share" is the ordinary UNC
    // spelling of another. The roots are written the way the settings file writes them, so the prefix is removed
    // here rather than tolerated in every comparison.
    if (buffer.rfind(L"\\\\?\\UNC\\", 0) == 0) {
        buffer.erase(0, 8);
        buffer.insert(0, L"\\\\");
    } else if (buffer.rfind(L"\\\\?\\", 0) == 0) {
        buffer.erase(0, 4);
    }
    // A trailing separator names the same folder, but it would defeat a separator-boundary compare, so it is
    // dropped here - except at a drive root, where it is part of the path ("C:\" is not "C:").
    while (buffer.size() > 3 && buffer.back() == L'\\')
        buffer.pop_back();
    canonical = std::move(buffer);
    return AgentPathRefusal::None;
}

// Opens `absolute` and fills the answer with what the kernel says about it. Nothing here looks at the wire text
// again: after this call the answer's canonical path is the object the caller will act on.
AgentPathRefusal CanonicalExisting(const std::wstring& absolute, AgentPathKind kind, AgentPathAnswer& answer) {
    // An op that only needs to recycle, rename or reveal a path never holds the right to read its bytes, and an op
    // that lists a folder or hands a file to the tray asks for exactly that.
    const DWORD access = kind == AgentPathKind::Any ? FILE_READ_ATTRIBUTES : GENERIC_READ;
    const HANDLE handle = CreateFileW(absolute.c_str(), access, kShareEverything, nullptr, OPEN_EXISTING,
                                      FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        answer.win32 = GetLastError();
        return AgentPathRefusal::OpenFailed;
    }
    answer.handle.Reset(handle);
    BY_HANDLE_FILE_INFORMATION information = {};
    if (!GetFileInformationByHandle(handle, &information)) {
        answer.win32 = GetLastError();
        answer.handle.Reset();
        return AgentPathRefusal::OpenFailed;
    }
    answer.is_folder = (information.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    // The open used FILE_FLAG_OPEN_REPARSE_POINT, so this handle is the link itself and not what it points at: a
    // final element that is a link is refused even when it resolves inside a root, because the page asked for a file
    // and a link is a different object that can be repointed after the check.
    if ((information.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        answer.handle.Reset();
        return AgentPathRefusal::ReparsePoint;
    }
    if (kind == AgentPathKind::File && answer.is_folder) {
        answer.handle.Reset();
        return AgentPathRefusal::NotAFile;
    }
    if (kind == AgentPathKind::Folder && !answer.is_folder) {
        answer.handle.Reset();
        return AgentPathRefusal::NotAFolder;
    }
    std::wstring canonical;
    const AgentPathRefusal refusal = CanonicalForHandle(handle, canonical, answer.win32);
    if (refusal != AgentPathRefusal::None) {
        answer.handle.Reset();
        return refusal;
    }
    answer.canonical = std::move(canonical);
    answer.size_bytes = answer.is_folder ? 0 : (static_cast<uint64_t>(information.nFileSizeHigh) << 32) |
                                                    information.nFileSizeLow;
    answer.last_write_unix_ms = FiletimeToUnixMs(information.ftLastWriteTime);
    return AgentPathRefusal::None;
}

bool IsNetworkPath(std::wstring_view normalized) {
    return normalized.size() >= 2 && normalized[0] == L'\\' && normalized[1] == L'\\';
}

// The rules of the two names a "\\server\share\..." path starts with: both have to be there, because a server alone is
// no folder, and the share must not be one of the names Win32 resolves to its own objects ("pipe", "mailslot", "IPC$")
// whatever server stands in front of them. The component rules every path goes through run over both names as well.
AgentPathRefusal CheckServerAndShare(std::wstring_view text) {
    const size_t server_end = text.find(L'\\', 2);
    if (server_end == std::wstring_view::npos || server_end == 2)
        return AgentPathRefusal::NoShare;
    const size_t share_end = text.find(L'\\', server_end + 1);
    const std::wstring_view share = text.substr(
        server_end + 1, share_end == std::wstring_view::npos ? std::wstring_view::npos : share_end - server_end - 1);
    if (share.empty())
        return AgentPathRefusal::NoShare;
    if (EqualsIgnoringCase(share, L"pipe") || EqualsIgnoringCase(share, L"mailslot") ||
        EqualsIgnoringCase(share, L"IPC$"))
        return AgentPathRefusal::DevicePrefix;
    return AgentPathRefusal::None;
}

// The text rules, applied to one wire path, with the text they were applied to written out. Every caller acts on
// `normalized` rather than on the bytes that arrived: a rule and a later step that each normalize their own copy can
// disagree about where a separator is, and the rename destination split is exactly such a step - it split on "\" while
// the rules had normalized "/" on a throwaway copy, so "C:\out\a/b.txt" was admitted as the folder "C:\out" and the
// one leaf "a/b.txt", and Win32 then resolved "a" on its own, past a junction nobody had opened.
AgentPathRefusal NormalizeWirePath(std::wstring_view path, std::wstring& normalized) {
    normalized.clear();
    if (path.empty())
        return AgentPathRefusal::Empty;
    if (path.size() > kMaxPathUnits)
        return AgentPathRefusal::TooLong;
    // Win32 treats "/" and "\" as the same separator, so normalizing them here changes no name. Refusing "/" instead
    // would refuse a path the person's own shell accepts.
    normalized.assign(path);
    for (wchar_t& character : normalized) {
        if (character == L'/')
            character = L'\\';
    }
    const std::wstring_view text(normalized);
    size_t start = 3;
    if (IsNetworkPath(text)) {
        if (text.size() >= 4 && (text[2] == L'?' || text[2] == L'.') && text[3] == L'\\')
            return AgentPathRefusal::DevicePrefix;
        const AgentPathRefusal refusal = CheckServerAndShare(text);
        if (refusal != AgentPathRefusal::None)
            return refusal;
        start = 2;
    } else if (text.size() < 3 || !IsAsciiLetter(text[0]) || text[1] != L':' || text[2] != L'\\') {
        return AgentPathRefusal::NotAbsolute;
    }
    while (start < text.size()) {
        const size_t separator = text.find(L'\\', start);
        const std::wstring_view component =
            text.substr(start, separator == std::wstring::npos ? std::wstring::npos : separator - start);
        start = separator == std::wstring::npos ? text.size() : separator + 1;
        // A repeated or trailing separator names the same object, so it is skipped rather than refused. A trailing
        // dot or space does not, which is why that one is refused below instead of being trimmed the same way.
        if (component.empty())
            continue;
        if (component == L"..")
            return AgentPathRefusal::ParentSegment;
        if (component == L".")
            return AgentPathRefusal::CurrentSegment;
        if (component.back() == L' ' || component.back() == L'.')
            return AgentPathRefusal::TrailingDotOrSpace;
        if (component.find(L':') != std::wstring_view::npos)
            return AgentPathRefusal::ColonAfterDrive;
        if (IsReservedDeviceName(component))
            return AgentPathRefusal::ReservedDeviceName;
    }
    return AgentPathRefusal::None;
}

// The open, then the roots. The text rules have already run on `absolute`, which is their normalized text and not
// the wire's: the folder a caller admitted and the name it appends are therefore one boundary, and the open asks for
// exactly the string the rules saw.
AgentPathAnswer AdmitAbsolute(const AgentRoots& roots, const std::wstring& absolute, AgentPathKind kind) {
    AgentPathAnswer answer;
    // Opening a network path makes Windows sign in to the server it names, so a share nobody configured is refused by
    // its text, before the open: the page must not be able to send this account's sign-in to a server of its choice.
    if (IsNetworkPath(absolute) && !roots.MayContainNetworkPath(absolute)) {
        answer.refusal = AgentPathRefusal::OutsideRoots;
        return answer;
    }
    answer.refusal = CanonicalExisting(absolute, kind, answer);
    if (answer.refusal != AgentPathRefusal::None)
        return answer;
    // A file admitted on its own (the settings file) is readable and nothing more: only a File-kind open, which asks
    // for read access, may land on it.
    const bool admitted_file = kind == AgentPathKind::File && roots.ContainsFile(answer.canonical);
    if (!roots.Contains(answer.canonical) && !admitted_file) {
        // The canonical path is dropped with the handle: an answer that was not admitted must not carry text an
        // operation could still use by mistake.
        answer.refusal = AgentPathRefusal::OutsideRoots;
        answer.handle.Reset();
        answer.canonical.clear();
        return answer;
    }
    return answer;
}

}  // namespace

int64_t FiletimeToUnixMs(const FILETIME& time) {
    const uint64_t ticks = (static_cast<uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
    if (ticks <= kFiletimeToUnixEpoch)
        return 0;
    return static_cast<int64_t>((ticks - kFiletimeToUnixEpoch) / 10000ull);
}

bool IsReservedDeviceComponent(std::wstring_view component) { return IsReservedDeviceName(component); }

void AgentHandle::Reset(HANDLE handle) {
    if (handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE)
        CloseHandle(handle_);
    handle_ = handle;
}

bool Utf8ToWide(std::string_view utf8, std::wstring& wide) {
    wide.clear();
    if (utf8.empty())
        return true;
    const int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()),
                                           nullptr, 0);
    if (needed <= 0)
        return false;
    wide.assign(static_cast<size_t>(needed), L'\0');
    const int written = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()),
                                            wide.data(), needed);
    if (written != needed) {
        wide.clear();
        return false;
    }
    return true;
}

bool WideToUtf8(std::wstring_view wide, std::string& utf8) {
    utf8.clear();
    if (wide.empty())
        return true;
    // WC_ERR_INVALID_CHARS rather than a replacement character: a path carrying an unpaired surrogate cannot be sent
    // as UTF-8 at all, and replacing the character would name a different file to the page.
    const int needed = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(), static_cast<int>(wide.size()),
                                           nullptr, 0, nullptr, nullptr);
    if (needed <= 0)
        return false;
    utf8.assign(static_cast<size_t>(needed), '\0');
    const int written = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(), static_cast<int>(wide.size()),
                                           utf8.data(), needed, nullptr, nullptr);
    if (written != needed) {
        utf8.clear();
        return false;
    }
    return true;
}

const char* AgentPathRefusalName(AgentPathRefusal refusal) {
    switch (refusal) {
        case AgentPathRefusal::None:
            return "none";
        case AgentPathRefusal::Empty:
            return "empty";
        case AgentPathRefusal::NotAbsolute:
            return "not_absolute";
        case AgentPathRefusal::Unc:
            return "unc";
        case AgentPathRefusal::NoShare:
            return "no_share";
        case AgentPathRefusal::DevicePrefix:
            return "device_prefix";
        case AgentPathRefusal::ParentSegment:
            return "parent_segment";
        case AgentPathRefusal::CurrentSegment:
            return "current_segment";
        case AgentPathRefusal::TrailingDotOrSpace:
            return "trailing_dot_or_space";
        case AgentPathRefusal::ColonAfterDrive:
            return "colon_after_drive";
        case AgentPathRefusal::ReservedDeviceName:
            return "reserved_device_name";
        case AgentPathRefusal::TooLong:
            return "too_long";
        case AgentPathRefusal::NoRoots:
            return "no_roots";
        case AgentPathRefusal::OutsideRoots:
            return "outside_roots";
        case AgentPathRefusal::ReparsePoint:
            return "reparse_point";
        case AgentPathRefusal::NotAFile:
            return "not_a_file";
        case AgentPathRefusal::NotAFolder:
            return "not_a_folder";
        case AgentPathRefusal::OpenFailed:
            return "open_failed";
        case AgentPathRefusal::NoCanonicalName:
            return "no_canonical_name";
        case AgentPathRefusal::NoLeafName:
            return "no_leaf_name";
    }
    return "unknown";
}

const char* AgentPathRefusalSentence(AgentPathRefusal refusal) {
    switch (refusal) {
        case AgentPathRefusal::None:
            return "";
        case AgentPathRefusal::Empty:
            return "No path was given.";
        case AgentPathRefusal::NotAbsolute:
            return "The path is not a full path that starts with a drive or a server.";
        case AgentPathRefusal::Unc:
            return "A program on a network location cannot be started from here unless it has a drive letter.";
        case AgentPathRefusal::NoShare:
            return "A network location needs a server and a shared folder, such as \\\\server\\share.";
        case AgentPathRefusal::DevicePrefix:
            return "A device path is not an ordinary drive path, so it was refused.";
        case AgentPathRefusal::ParentSegment:
            return "The path climbs out of its folder with '..', so it was refused.";
        case AgentPathRefusal::CurrentSegment:
            return "The path carries a '.' segment, so it was refused.";
        case AgentPathRefusal::TrailingDotOrSpace:
            return "A name ending in a dot or a space was refused: Windows would open a different file.";
        case AgentPathRefusal::ColonAfterDrive:
            return "A colon past the drive letter was refused: it would name an alternate data stream.";
        case AgentPathRefusal::ReservedDeviceName:
            return "A reserved device name such as CON or NUL was refused.";
        case AgentPathRefusal::TooLong:
            return "The path is longer than Windows can address.";
        case AgentPathRefusal::NoRoots:
            return "The agent knows no folder it may work in, so no path was admitted.";
        case AgentPathRefusal::OutsideRoots:
            return "The path is not inside one of the folders the settings name.";
        case AgentPathRefusal::ReparsePoint:
            return "The path is a link or a junction; the agent only works with real files and folders.";
        case AgentPathRefusal::NotAFile:
            return "The path is a folder, not a file.";
        case AgentPathRefusal::NotAFolder:
            return "The path is a file, not a folder.";
        case AgentPathRefusal::OpenFailed:
            return "The path could not be opened as the desktop user.";
        case AgentPathRefusal::NoCanonicalName:
            return "The path that was opened could not be named, so it was refused.";
        case AgentPathRefusal::NoLeafName:
            return "The path ends in a separator, so it has no name to give.";
    }
    return "The path was refused.";
}

bool IsMissingTarget(AgentPathRefusal refusal, unsigned long win32) {
    return refusal == AgentPathRefusal::OpenFailed && (win32 == ERROR_FILE_NOT_FOUND || win32 == ERROR_PATH_NOT_FOUND);
}

namespace {

// A root that is resolved when an admission first needs it, as its normalized text: a folder that did not exist when it
// was added, or one on the network.
struct DeferredRoot {
    std::wstring text;
    bool network = false;
};

}  // namespace

struct AgentRoots::State {
    std::mutex mutex;
    std::vector<std::wstring> roots;
    std::vector<std::wstring> files;
    std::vector<DeferredRoot> deferred;
    // The network roots as the settings spell them. A server can answer under another name than the one it was asked
    // by, so the text check in front of an open knows both spellings.
    std::vector<std::wstring> network_texts;
};

namespace {

// Resolves one root's normalized text through its own handle: the canonical folder, or the refusal that keeps it out.
AgentPathRefusal ResolveRoot(const std::wstring& text, std::wstring& canonical, DWORD& win32) {
    AgentPathAnswer answer;
    const AgentPathRefusal refusal = CanonicalExisting(text, AgentPathKind::Any, answer);
    win32 = answer.win32;
    if (refusal != AgentPathRefusal::None)
        return refusal;
    if (!answer.is_folder)
        return AgentPathRefusal::NotAFolder;
    canonical = std::move(answer.canonical);
    return AgentPathRefusal::None;
}

std::wstring TrimSeparators(std::wstring text) {
    while (text.size() > 3 && text.back() == L'\\')
        text.pop_back();
    return text;
}

bool RootContains(const std::wstring& root, std::wstring_view canonical) {
    if (canonical.size() < root.size())
        return false;
    // NOLINTNEXTLINE(bugprone-suspicious-stringview-data-usage) - both lengths are passed
    if (CompareStringOrdinal(canonical.data(), static_cast<int>(root.size()), root.data(),
                             static_cast<int>(root.size()), TRUE) != CSTR_EQUAL)
        return false;
    if (canonical.size() == root.size())
        return true;
    // The root is a prefix, so the next character decides: a separator means the path is below it, and anything else
    // means the path only shares the spelling ("C:\out" and "C:\out-evil" are different folders).
    return root.back() == L'\\' || canonical[root.size()] == L'\\';
}

void AddUnique(std::vector<std::wstring>& list, std::wstring value) {
    if (std::find(list.begin(), list.end(), value) == list.end())
        list.push_back(std::move(value));
}

void AddDeferred(std::vector<DeferredRoot>& list, std::wstring text, bool network) {
    const bool known = std::any_of(list.begin(), list.end(),
                                   [&text](const DeferredRoot& root) { return root.text == text; });
    if (!known)
        list.push_back({std::move(text), network});
}

// True for a share and for a drive letter that stands for one. GetDriveTypeW answers from the drive table, so asking
// does not touch the network.
bool IsNetworkRoot(const std::wstring& text) {
    if (IsNetworkPath(text))
        return true;
    return GetDriveTypeW(text.substr(0, 3).c_str()) == DRIVE_REMOTE;
}

// Whether resolving `root` could make `canonical` an admitted path at all. A folder on the network resolves to its
// share, so a path on a local drive never waits for a server to answer.
bool MayResolveTo(const DeferredRoot& root, std::wstring_view canonical) {
    return !root.network || IsNetworkPath(canonical) ||
           EqualsIgnoringCase(canonical.substr(0, 2), std::wstring_view(root.text).substr(0, 2));
}

}  // namespace

AgentRoots::AgentRoots() : state_(std::make_shared<State>()) {}

bool AgentRoots::Add(std::wstring_view folder, AgentPathRefusal& refusal, bool* deferred) {
    if (deferred != nullptr)
        *deferred = false;
    std::wstring text;
    // A root goes through the same text rules as a wire path, and the open below asks for the normalized text of those
    // rules.
    refusal = NormalizeWirePath(folder, text);
    if (refusal != AgentPathRefusal::None)
        return false;
    // Opening a folder of a server that is off or asleep takes Windows many seconds, and this runs before the agent
    // answers the tray's handshake. Such a root is therefore resolved by the first path that asks for it.
    if (IsNetworkRoot(text)) {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (IsNetworkPath(text))
            AddUnique(state_->network_texts, text);
        AddDeferred(state_->deferred, std::move(text), true);
        if (deferred != nullptr)
            *deferred = true;
        return false;
    }
    std::wstring canonical;
    DWORD win32 = 0;
    refusal = ResolveRoot(text, canonical, win32);
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (refusal != AgentPathRefusal::None) {
        if (IsMissingTarget(refusal, win32)) {
            AddDeferred(state_->deferred, std::move(text), false);
            if (deferred != nullptr)
                *deferred = true;
        }
        return false;
    }
    AddUnique(state_->roots, std::move(canonical));
    return true;
}

bool AgentRoots::AddFile(std::wstring_view file, AgentPathRefusal& refusal) {
    refusal = AgentPathRefusal::None;
    std::wstring text;
    refusal = NormalizeWirePath(file, text);
    if (refusal != AgentPathRefusal::None)
        return false;
    AgentPathAnswer answer;
    refusal = CanonicalExisting(text, AgentPathKind::File, answer);
    if (refusal != AgentPathRefusal::None)
        return false;
    std::lock_guard<std::mutex> lock(state_->mutex);
    AddUnique(state_->files, std::move(answer.canonical));
    return true;
}

bool AgentRoots::empty() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->roots.empty() && state_->files.empty() && state_->deferred.empty();
}

size_t AgentRoots::size() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->roots.size();
}

size_t AgentRoots::deferred() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->deferred.size();
}

bool AgentRoots::ContainsFile(const std::wstring_view canonical) const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    for (const std::wstring& file : state_->files) {
        if (canonical.size() == file.size() &&
            CompareStringOrdinal(canonical.data(), static_cast<int>(canonical.size()), file.data(),
                                 static_cast<int>(file.size()), TRUE) == CSTR_EQUAL)
            return true;
    }
    return false;
}

bool AgentRoots::Contains(const std::wstring_view canonical) const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    for (const std::wstring& root : state_->roots) {
        if (RootContains(root, canonical))
            return true;
    }
    // Only a miss pays for the deferred roots, and each is opened once per miss until it resolves: a folder that came
    // into existence becomes a root through its own handle, one that turned out to be a link or a file is dropped for
    // good, and one that is still missing stays deferred. One on the network stays deferred whatever kept it from
    // opening, because a server can come back and a sign-in can succeed later.
    bool contained = false;
    std::vector<DeferredRoot> still_deferred;
    for (DeferredRoot& root : state_->deferred) {
        if (!MayResolveTo(root, canonical)) {
            still_deferred.push_back(std::move(root));
            continue;
        }
        std::wstring resolved;
        DWORD win32 = 0;
        const AgentPathRefusal refusal = ResolveRoot(root.text, resolved, win32);
        if (refusal == AgentPathRefusal::None) {
            contained = contained || RootContains(resolved, canonical);
            AddUnique(state_->roots, std::move(resolved));
        } else if (IsMissingTarget(refusal, win32) || (root.network && refusal == AgentPathRefusal::OpenFailed)) {
            still_deferred.push_back(std::move(root));
        }
    }
    state_->deferred = std::move(still_deferred);
    return contained;
}

bool AgentRoots::MayContainNetworkPath(const std::wstring_view normalized) const {
    {
        std::lock_guard<std::mutex> lock(state_->mutex);
        for (const std::wstring& text : state_->network_texts) {
            if (RootContains(TrimSeparators(text), normalized))
                return true;
        }
    }
    // A drive letter's root knows its share only once it has been resolved, which Contains does for it.
    return Contains(normalized);
}

AgentPathRefusal CheckWirePath(std::wstring_view path) {
    // The rules alone: a caller that has a later step which needs a separator boundary takes NormalizeWirePath instead,
    // so the step and the rules cannot be looking at two different spellings of one path.
    std::wstring normalized;
    return NormalizeWirePath(path, normalized);
}

void AddAgentRoots(const std::vector<std::string>& arguments, AgentRoots& roots,
                   std::vector<AgentRootArgument>& refused) {
    for (const std::string& argument : arguments) {
        std::wstring folder;
        AgentPathRefusal refusal = AgentPathRefusal::Empty;
        bool deferred = false;
        // Add() sets `refusal` itself, so the initial Empty is what a value that is not even UTF-8 reports; there is no
        // folder text to name a better rule by.
        if (Utf8ToWide(argument, folder) && roots.Add(folder, refusal, &deferred))
            continue;
        refused.push_back({argument, refusal, deferred});
    }
}

void AddAgentFiles(const std::vector<std::string>& arguments, AgentRoots& roots,
                   std::vector<AgentRootArgument>& refused) {
    for (const std::string& argument : arguments) {
        std::wstring file;
        AgentPathRefusal refusal = AgentPathRefusal::Empty;
        if (Utf8ToWide(argument, file) && roots.AddFile(file, refusal))
            continue;
        refused.push_back({argument, refusal});
    }
}

AgentPathAnswer AdmitExistingPath(const AgentRoots& roots, std::string_view wire, AgentPathKind kind) {
    AgentPathAnswer answer;
    // No roots is an operator problem, not a path problem, and it is answered first so the page can say so.
    if (roots.empty()) {
        answer.refusal = AgentPathRefusal::NoRoots;
        return answer;
    }
    std::wstring path;
    if (!Utf8ToWide(wire, path) || path.empty()) {
        answer.refusal = AgentPathRefusal::Empty;
        return answer;
    }
    std::wstring normalized;
    answer.refusal = NormalizeWirePath(path, normalized);
    if (answer.refusal != AgentPathRefusal::None)
        return answer;
    return AdmitAbsolute(roots, normalized, kind);
}

AgentPathAnswer AdmitNewPath(const AgentRoots& roots, std::string_view wire) {
    AgentPathAnswer answer;
    if (roots.empty()) {
        answer.refusal = AgentPathRefusal::NoRoots;
        return answer;
    }
    std::wstring path;
    if (!Utf8ToWide(wire, path) || path.empty()) {
        answer.refusal = AgentPathRefusal::Empty;
        return answer;
    }
    std::wstring normalized;
    answer.refusal = NormalizeWirePath(path, normalized);
    if (answer.refusal != AgentPathRefusal::None)
        return answer;
    // The split is taken on the very string the rules ran on, so the folder that is admitted and the name that is
    // appended to it cannot disagree about where the boundary is: one "/" left in the leaf would be a second separator
    // the open below resolves on its own, past a folder this answer never checked. At a drive root the parent is "C:\"
    // and not "C:", which would be a drive-relative path and no folder at all.
    const size_t separator = normalized.rfind(L'\\');
    const std::wstring_view leaf =
        separator == std::wstring::npos ? std::wstring_view() : std::wstring_view(normalized).substr(separator + 1);
    if (leaf.empty()) {
        answer.refusal = AgentPathRefusal::NoLeafName;
        return answer;
    }
    const size_t parent_length = separator == 2 ? 3 : separator;
    AgentPathAnswer folder = AdmitAbsolute(roots, normalized.substr(0, parent_length), AgentPathKind::Folder);
    if (!folder.ok())
        return folder;
    answer.canonical = JoinPath(folder.canonical, leaf);
    answer.is_folder = false;
    return answer;
}

namespace {

AgentPathAnswer ResolvePicked(std::wstring_view path, bool folder) {
    AgentPathAnswer answer;
    if (path.empty()) {
        answer.refusal = AgentPathRefusal::Empty;
        return answer;
    }
    std::wstring text;
    answer.refusal = NormalizeWirePath(path, text);
    if (answer.refusal != AgentPathRefusal::None)
        return answer;
    answer.refusal = CanonicalExisting(text, AgentPathKind::Any, answer);
    if (answer.refusal != AgentPathRefusal::None)
        return answer;
    if (answer.is_folder != folder) {
        answer.refusal = folder ? AgentPathRefusal::NotAFolder : AgentPathRefusal::NotAFile;
        answer.handle.Reset();
        answer.canonical.clear();
        return answer;
    }
    // The kernel names a path on a mapped drive by its share. The person chose the drive, and Windows signs in to the
    // share with what it keeps for that drive, so the drive is what the settings get.
    if (IsNetworkPath(answer.canonical) && !IsNetworkPath(text))
        answer.canonical = TrimSeparators(std::move(text));
    return answer;
}

}  // namespace

AgentPathAnswer ResolvePickedFolder(std::wstring_view path) { return ResolvePicked(path, /*folder=*/true); }

AgentPathAnswer ResolvePickedProgram(std::wstring_view path) { return ResolvePicked(path, /*folder=*/false); }

AgentPathAnswer NearestExistingFolder(std::wstring_view path) {
    AgentPathAnswer answer;
    std::wstring text;
    answer.refusal = path.empty() ? AgentPathRefusal::Empty : NormalizeWirePath(path, text);
    while (answer.refusal == AgentPathRefusal::None) {
        AgentPathAnswer folder = ResolvePickedFolder(text);
        if (folder.ok())
            return folder;
        text = TrimSeparators(std::move(text));
        const size_t separator = text.rfind(L'\\');
        // Only a name that is not there is climbed past. A parent has to be left to climb to: the drive's own folder,
        // or at least the share.
        if ((!folder.missing() && folder.refusal != AgentPathRefusal::NotAFolder) ||
            separator == std::wstring::npos || text.size() <= 3)
            return folder;
        text.resize(separator == 2 ? 3 : separator);
        const std::wstring spelled = text;
        if (NormalizeWirePath(spelled, text) != AgentPathRefusal::None)
            return folder;
    }
    return answer;
}

AgentPathAnswer ResolveLaunchTarget(std::wstring_view path) {
    AgentPathAnswer answer;
    if (path.empty()) {
        answer.refusal = AgentPathRefusal::Empty;
        return answer;
    }
    std::wstring text;
    answer.refusal = NormalizeWirePath(path, text);
    if (answer.refusal != AgentPathRefusal::None)
        return answer;
    if (IsNetworkPath(text)) {
        answer.refusal = AgentPathRefusal::Unc;
        return answer;
    }
    // Attributes, not content: a launch reads nothing of the program, so it never needs the right to read its bytes.
    answer.refusal = CanonicalExisting(text, AgentPathKind::Any, answer);
    if (answer.refusal != AgentPathRefusal::None)
        return answer;
    // A folder is not a program. The refusal is the same one every file op answers for a folder, so the page has one
    // sentence to render rather than a launch-shaped second one.
    if (answer.is_folder) {
        answer.refusal = AgentPathRefusal::NotAFile;
        answer.handle.Reset();
        answer.canonical.clear();
    }
    return answer;
}

}  // namespace ce::frontend::agent
