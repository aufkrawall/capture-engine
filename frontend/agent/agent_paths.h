// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// Path confinement for the desktop-user agent (llm-wiki/webui.md, slice 1C item 4).
//
// Every path the page can name arrives on the pipe as one UTF-8 string, and that string is never the thing an
// operation acts on. It is treated as a reference: the agent resolves it as the desktop user, asks the kernel which
// path it actually opened (GetFinalPathNameByHandleW), and only then decides whether the resolved path is inside
// one of the folders the settings name. There are exactly two answers - admitted, with the canonical path and the
// open handle, or refused with a named rule and a sentence the page renders - because a clamped path and a path that
// quietly resolves somewhere else are the two failure modes this module exists to remove.
//
// Why the decision is taken after the open rather than on the text:
//   - "." and ".." are refused outright, since a request that climbs out of its folder is an attack and not a typo,
//     but a text check alone can never be enough: the file system can change between the check and the open.
//   - A junction or a symbolic link anywhere along the way would resolve the open to another folder, so the answer
//     is taken from the handle. The kernel's final path is a fact; the caller's spelling is a claim.
//   - The final element itself must not be a reparse point, even when it resolves inside a root, because the page
//     asked for a file and a link is a different object that can be repointed later.
//   - Windows rewrites some names before resolving them - a trailing dot or space is stripped and CON/NUL name
//     devices - so a name Windows would rewrite is refused instead of trimmed. Trimming makes two different requests
//     name one file, which is a silent clamp of a security input.
//
// The roots are canonicalized through their own handles when they are added, and compared case-insensitively on a
// separator boundary. A plain text prefix compare would admit "C:\out-evil" for the root "C:\out", which is the one
// bug this module must not have.

#include <windows.h>

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace ce::frontend::agent {

// UTF-8 (the wire's text) to UTF-16 (what every Win32 call takes) and back. False when the text is not encodable;
// nothing is written in that case, so a caller can answer a refusal instead of acting on a half-converted path.
bool Utf8ToWide(std::string_view utf8, std::wstring& wide);

// True when this one path component is a name Win32 resolves to a device rather than to a file: CON, PRN, AUX, NUL,
// CONIN$, CONOUT$, COM1..COM9 and LPT1..LPT9, each with or without an extension. The agent applies it to every path a
// page sends, and anything else that opens a path it did not write has to apply it too - a folder does not make "COM1"
// a file.
bool IsReservedDeviceComponent(std::wstring_view component);
bool WideToUtf8(std::wstring_view wide, std::string& utf8);

// A FILETIME as Unix milliseconds; 0 for a time at or before 1970, which no file this agent lists was written at.
int64_t FiletimeToUnixMs(const FILETIME& time);

// One Win32 handle with one owner. The agent hands a file handle to the tray through the wire, so ownership has to
// be explicit: the lease either still holds it or has been released into the table that keeps it alive for the
// round trip the tray needs.
class AgentHandle {
public:
    AgentHandle() = default;
    explicit AgentHandle(HANDLE handle) : handle_(handle) {}
    ~AgentHandle() { Reset(); }
    AgentHandle(const AgentHandle&) = delete;
    AgentHandle& operator=(const AgentHandle&) = delete;
    AgentHandle(AgentHandle&& other) noexcept : handle_(other.handle_) { other.handle_ = nullptr; }
    AgentHandle& operator=(AgentHandle&& other) noexcept {
        if (this != &other) {
            Reset();
            handle_ = other.handle_;
            other.handle_ = nullptr;
        }
        return *this;
    }

    HANDLE get() const { return handle_; }
    explicit operator bool() const { return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE; }
    // The value as the protocol carries it: the number the tray passes to DuplicateHandle for this process.
    int64_t WireValue() const {
        return static_cast<int64_t>(reinterpret_cast<uintptr_t>(handle_));
    }
    HANDLE Release() {
        const HANDLE released = handle_;
        handle_ = nullptr;
        return released;
    }
    void Reset(HANDLE handle = nullptr);

private:
    HANDLE handle_ = nullptr;
};

// Why a path was not admitted. Every value has a stable name that is safe to log and never carries wire data, and
// every value but None has a sentence; a refusal is therefore always something the page can render.
enum class AgentPathRefusal {
    None = 0,
    Empty,               // the wire carried no path at all
    NotAbsolute,         // not "X:\..." - a drive-relative or relative path names no fixed object
    Unc,                 // \\server\share named as a program to start (ResolveLaunchTarget)
    NoShare,             // \\server without a shared folder behind it
    DevicePrefix,        // \\?\ or \\.\ written out on the wire
    ParentSegment,       // a ".." component: the request climbs out of its folder
    CurrentSegment,      // a "." component
    TrailingDotOrSpace,  // a name Windows strips to a different name
    ColonAfterDrive,     // a colon past the drive letter: an alternate data stream, or a second drive
    ReservedDeviceName,  // CON, NUL, COM1 ... which Win32 resolves to a device, not to a file
    TooLong,             // longer than a Win32 path can be
    NoRoots,             // the agent has no root at all, so nothing is admitted
    OutsideRoots,        // resolved, but under none of the roots
    ReparsePoint,        // the target is a link or a junction
    NotAFile,            // the target is a folder and the op needs a file
    NotAFolder,          // the target is a file and the op needs a folder
    OpenFailed,          // the desktop user cannot open it; `win32` says why
    NoCanonicalName,     // the handle could not be asked for its final path
    NoLeafName,          // the path ends in a separator, so a new name has no name to give
};

const char* AgentPathRefusalName(AgentPathRefusal refusal);
// True when an open failed because nothing stands at the path (Win32 "file not found" or "path not found").
bool IsMissingTarget(AgentPathRefusal refusal, unsigned long win32);
// The sentence the page shows. Never empty for any value but None.
const char* AgentPathRefusalSentence(AgentPathRefusal refusal);

// What an op needs from the target. The kind decides the access the open asks for, so an op that only needs to
// recycle a file never holds the right to read its bytes.
enum class AgentPathKind {
    Any,     // a file or a folder; the open asks for attributes only
    File,    // content is wanted: the open asks for read access
    Folder,  // the folder's entries are wanted: the open asks for read access
};

// What the confinement decided, whether it admitted the path or refused it. `canonical` is the only text an
// operation may use: it is the path the kernel reported for the opened object, with the "\\?\" prefix removed and
// without a trailing separator except at a drive root.
struct AgentPathAnswer {
    AgentPathRefusal refusal = AgentPathRefusal::None;
    // The code behind OpenFailed and NoCanonicalName; 0 for every rule that needs no file system.
    DWORD win32 = 0;
    std::wstring canonical;
    AgentHandle handle;  // the opened target, owned by the answer
    bool is_folder = false;
    // The file's size. A folder reports 0, because its recursive size is a scan this op never asked to run.
    uint64_t size_bytes = 0;
    // Unix milliseconds, so the wire needs no FILETIME and no time zone.
    int64_t last_write_unix_ms = 0;

    bool ok() const { return refusal == AgentPathRefusal::None; }
    // The target does not exist: the refusal a page can answer with an empty state rather than an error.
    bool missing() const { return IsMissingTarget(refusal, win32); }
};

// The folders an admitted path has to be inside. A root is stored canonicalized, so the check compares the path the
// kernel reported with the folder the settings named, not two spellings of it.
class AgentRoots {
public:
    AgentRoots();
    // Adds `folder` when it is an existing, non-reparse directory and passes the same text rules a wire path does;
    // false and `refusal` when it is not. A root that cannot be resolved is never admitted as text: its spelling would
    // admit whatever a later junction puts there. A folder that does not exist yet (OpenFailed with "file or path not
    // found") is the one exception that is kept, as a deferred root: the runtime creates the recordings folder at the
    // first recording and the benchmarks folder at the first report, long after this agent started, and a deferred
    // root is resolved through its own handle - by exactly the rules of this call - the first time an admission needs
    // it, so it admits nothing until a real folder stands at that spelling. A folder on the network, written as a share
    // or through a mapped drive, is always deferred and never opened here: `refusal` is then None, because nothing is
    // wrong with it. `deferred` says whether the folder was kept that way.
    bool Add(std::wstring_view folder, AgentPathRefusal& refusal, bool* deferred = nullptr);
    // Admits one existing, non-reparse file for reading only - the settings file, whose folder is deliberately not a
    // root (it may be the install folder, where a rename or a recycle has no business). A file admitted here is
    // readable through a File-kind admission and through nothing else.
    bool AddFile(std::wstring_view file, AgentPathRefusal& refusal);
    // True when nothing could ever be admitted: no root, no file and no deferred root.
    bool empty() const;
    // The resolved roots; a deferred root counts once it has been resolved.
    size_t size() const;
    size_t deferred() const;
    // True when `canonical` is a root itself or lies below one, ignoring case on a separator boundary. A path under no
    // resolved root first gives each deferred root its chance to resolve.
    bool Contains(const std::wstring_view canonical) const;
    // True when a "\\server\share" text may be opened at all, which is decided before the open: it names something in a
    // configured folder, spelled as the settings spell the share or as the server answered. What the open then finds is
    // still checked with Contains.
    bool MayContainNetworkPath(const std::wstring_view normalized) const;
    // True when `canonical` is exactly one of the files AddFile admitted, ignoring case.
    bool ContainsFile(const std::wstring_view canonical) const;

private:
    // One admission for every copy: the file operations, the thumbnail, the probe and the segmenter each hold a copy,
    // and a deferred root one of them resolves is then resolved for all of them. The mutex is what lets a const check
    // resolve one.
    struct State;
    std::shared_ptr<State> state_;
};

// The rules that need no file system, applied to one wire path: it must be drive-absolute or start with a server and a
// share, must not be a device path, must not contain a "." or ".." component, and no component may be a name Windows would rewrite.
// Exposed so the table of refused spellings is pinned by name rather than inferred from a failed open. A caller that
// needs the text these rules ran on - the rename destination, which splits it - gets it from the same normalization
// instead of repeating it, so the rule and the step after it cannot disagree about where a separator is.
AgentPathRefusal CheckWirePath(std::wstring_view path);

// One --root= value and what became of it. `refusal` is None when the folder was admitted into `roots`.
struct AgentRootArgument {
    std::string text;
    AgentPathRefusal refusal = AgentPathRefusal::None;
    bool deferred = false;  // a folder that does not exist yet, kept and resolved once it does (AgentRoots::Add)
};

// Adds every --root= value the tray put on this process's launch line. Values that cannot be admitted are dropped and
// reported in `refused` rather than refused as a launch failure: the agent is still useful with fewer roots, and a
// request under a dropped folder is then refused with a sentence instead of being served against a spelling nobody
// resolved. This is a function of its own so the handoff from the tray's settings to the agent's roots is tested.
void AddAgentRoots(const std::vector<std::string>& arguments, AgentRoots& roots,
                   std::vector<AgentRootArgument>& refused);
// The same for every --file= value: each becomes one read-only admitted file (AgentRoots::AddFile).
void AddAgentFiles(const std::vector<std::string>& arguments, AgentRoots& roots,
                   std::vector<AgentRootArgument>& refused);

// Resolves `wire` and admits it only when the kernel's final path is inside one of `roots`. `kind` narrows what the
// target may be and what access the open asks for.
AgentPathAnswer AdmitExistingPath(const AgentRoots& roots, std::string_view wire, AgentPathKind kind);

// The destination of a rename, which by definition does not exist yet. Its folder is admitted exactly like any other
// path and the leaf is appended to the canonical folder, so the answer is a real path below a root and never a
// spelling that a junction could redirect later. The folder and the leaf are cut from the normalized text the rules
// were applied to, never from the wire's own separators: one "/" left in the leaf would be a separator the folder this
// answer admitted had never been checked for.
AgentPathAnswer AdmitNewPath(const AgentRoots& roots, std::string_view wire);

// The folder a picker returned, as the dialog reported it. It is deliberately not root-confined: the roots come from
// the settings and the picker exists to change those settings, so requiring its answer to be an existing root would
// make the op useless. The answer is still canonicalized and still refuses a link, because the page must never be
// handed a spelling that means something else later. A folder on a mapped drive is the one answer that keeps the
// spelling the person chose instead of the share the kernel names.
AgentPathAnswer ResolvePickedFolder(std::wstring_view path);
// The same for the program file a person chose.
AgentPathAnswer ResolvePickedProgram(std::wstring_view path);

// The folder `path` names, or the closest one above it that exists, resolved the way a picked folder is. It decides where
// a folder dialog opens, so a path that names nothing usable is an answer the caller goes on without.
AgentPathAnswer NearestExistingFolder(std::wstring_view path);

// The program a launch names (slice 1C item 5). Admitted by its shape, never against the roots: a launch starts the
// program the person configured - a profile's `launch=` line or its executable - and not a file the page invents, so
// confining it to the output, replay, screenshot and benchmark folders would refuse every game the settings name
// (a game lives in `C:\Games` or under a launcher, never in one of those). What remains is exactly the rule that
// keeps the op honest: an absolute drive path, no UNC or device spelling, no `..` and no name Windows would rewrite,
// no link as the final element, and a file that exists. What the launch starts is the path this answer named - not the
// caller's spelling - resolved once more by the kernel when the process is created: a file replaced, or a junction
// created at an ancestor name, between admission and that call is what runs, so the launch body compares the created
// process's image with `canonical` and logs a line when they differ instead of claiming they cannot (agent_launch.h).
AgentPathAnswer ResolveLaunchTarget(std::wstring_view path);

}  // namespace ce::frontend::agent
