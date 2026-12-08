// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The confined read of a file the agent wrote into its cache (see webui_agent_cache_file.h for the proof it owns).
#include "frontend/webui/webui_agent_cache_file.h"

#include <windows.h>

#include <string>
#include <string_view>

#include "frontend/agent/agent_paths.h"

namespace ce::frontend::webui {
namespace {

class HandleOwner {
public:
    explicit HandleOwner(HANDLE handle) : handle_(handle) {}
    ~HandleOwner() {
        if (handle_ != INVALID_HANDLE_VALUE)
            CloseHandle(handle_);
    }
    HandleOwner(const HandleOwner&) = delete;
    HandleOwner& operator=(const HandleOwner&) = delete;
    HANDLE get() const { return handle_; }
    bool valid() const { return handle_ != INVALID_HANDLE_VALUE; }

private:
    HANDLE handle_;
};

}  // namespace

bool IsOpenableAgentPath(const std::wstring& path) {
    if (path.size() < 3 || path[1] != L':' || (path[2] != L'\\' && path[2] != L'/'))
        return false;
    const bool letter = (path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z');
    if (!letter || path.find(L':', 2) != std::wstring::npos)
        return false;
    size_t start = 3;
    while (start <= path.size()) {
        size_t end = path.find_first_of(L"\\/", start);
        if (end == std::wstring::npos)
            end = path.size();
        if (end > start &&
            ce::frontend::agent::IsReservedDeviceComponent(std::wstring_view(path).substr(start, end - start)))
            return false;
        if (end == path.size())
            break;
        start = end + 1;
    }
    return true;
}

AgentCacheRead ReadAgentCacheFile(const std::wstring& path, const std::wstring& cache_root, uint64_t promised,
                                  uint64_t max_bytes, std::string& bytes) {
    bytes.clear();
    if (!IsOpenableAgentPath(path))
        return AgentCacheRead::Unopenable;
    // FILE_FLAG_OPEN_REPARSE_POINT opens a leaf link itself rather than traversing it, so a planted reparse point
    // cannot make an elevated tray open an arbitrary target before the handle is checked.
    const HandleOwner file(CreateFileW(path.c_str(), GENERIC_READ,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                       FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_REPARSE_POINT,
                                       nullptr));
    if (!file.valid())
        return AgentCacheRead::Unopenable;
    BY_HANDLE_FILE_INFORMATION info = {};
    if (GetFileInformationByHandle(file.get(), &info) == FALSE)
        return AgentCacheRead::Unopenable;
    // Refuse reparse points, directories and hard-linked files (a hard link keeps its planted name, so one link is
    // what makes this name the file's only one) before inspecting or reading anything further.
    if ((info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0 ||
        info.nNumberOfLinks != 1)
        return AgentCacheRead::Outside;
    // The kernel's own answer for the handle, not the spelling that was handed over: an ancestor junction planted in
    // the cache folder would otherwise let a reply name any file at all.
    std::wstring resolved(32768, L'\0');
    const DWORD length = GetFinalPathNameByHandleW(file.get(), resolved.data(), static_cast<DWORD>(resolved.size()),
                                                   FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    resolved.resize(length > 0 && length < resolved.size() ? length : 0);
    // "\\?\" is how the kernel spells a volume-qualified path; the admission's own comparison is written for the plain
    // spelling, so the prefix is cut here rather than made part of that rule.
    if (resolved.rfind(L"\\\\?\\", 0) == 0)
        resolved.erase(0, 4);
    agent::AgentRoots roots;
    agent::AgentPathRefusal refusal = agent::AgentPathRefusal::None;
    if (!cache_root.empty())
        (void)roots.Add(cache_root, refusal);
    const bool inside = !resolved.empty() && roots.Contains(resolved);
    if (!inside)
        return AgentCacheRead::Outside;
    const uint64_t size = (static_cast<uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
    if (size == 0 || size != promised || size > max_bytes)
        return AgentCacheRead::SizeMismatch;
    bytes.assign(static_cast<size_t>(size), '\0');
    size_t read = 0;
    while (read < bytes.size()) {
        DWORD received = 0;
        const DWORD want = static_cast<DWORD>(bytes.size() - read);
        if (ReadFile(file.get(), bytes.data() + read, want, &received, nullptr) == FALSE || received == 0) {
            bytes.clear();
            return AgentCacheRead::ReadFailed;
        }
        read += received;
    }
    return AgentCacheRead::Ok;
}

const char* AgentCacheReadName(AgentCacheRead read) {
    switch (read) {
        case AgentCacheRead::Ok:
            return "ok";
        case AgentCacheRead::Unopenable:
            return "unopenable";
        case AgentCacheRead::Outside:
            return "outside_cache";
        case AgentCacheRead::SizeMismatch:
            return "size_mismatch";
        case AgentCacheRead::ReadFailed:
            return "read_failed";
    }
    return "unknown";
}

}  // namespace ce::frontend::webui
