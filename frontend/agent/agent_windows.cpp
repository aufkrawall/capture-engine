// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// list_windows (agent_windows.h): the record format, the ranking of program windows and the Win32 reads behind them.
#include "frontend/agent/agent_windows.h"

#include <windows.h>

#include <knownfolders.h>
#include <shlobj.h>

#include <algorithm>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "frontend/agent/agent_paths.h"

namespace ce::frontend::agent {
namespace {

constexpr char kSeparator = '|';

// The longest prefix of `text` that is at most `bound` bytes and ends on a UTF-8 character boundary.
std::string CutUtf8(std::string text, size_t bound) {
    if (text.size() <= bound)
        return text;
    size_t end = bound;
    while (end > 0 && (static_cast<unsigned char>(text[end]) & 0xC0u) == 0x80u)
        --end;
    text.resize(end);
    return text;
}

// A title as one line of text: control characters become spaces, so a record never carries a line break or a NUL.
std::string CleanTitle(std::string title) {
    for (char& c : title) {
        if (static_cast<unsigned char>(c) < 0x20u || c == 0x7F)
            c = ' ';
    }
    return CutUtf8(std::move(title), kMaxNameBytes);
}

bool IsDecimal(std::string_view text) {
    if (text.empty() || text.size() > 10)
        return false;
    return std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; });
}

std::wstring Folded(std::wstring_view text) {
    std::wstring out(text);
    if (!out.empty())
        CharLowerBuffW(out.data(), static_cast<DWORD>(out.size()));
    return out;
}

// True when `path` lies inside `folder` (or is it), compared without case on a separator boundary.
bool IsInside(std::wstring_view path, std::wstring_view folder) {
    if (folder.empty() || path.size() < folder.size())
        return false;
    if (Folded(path.substr(0, folder.size())) != Folded(folder))
        return false;
    return path.size() == folder.size() || folder.back() == L'\\' || path[folder.size()] == L'\\';
}

}  // namespace

std::string FormatWindowRecord(const AgentWindowRecord& record) {
    std::string text = std::to_string(record.pid);
    text.push_back(kSeparator);
    text += record.executable;
    text.push_back(kSeparator);
    text += CleanTitle(record.title);
    return text;
}

bool ReadWindowRecord(std::string_view text, AgentWindowRecord& out) {
    std::string_view parts[2];
    std::string_view rest = text;
    for (std::string_view& part : parts) {
        const size_t at = rest.find(kSeparator);
        if (at == std::string_view::npos)
            return false;
        part = rest.substr(0, at);
        rest.remove_prefix(at + 1);
    }
    if (!IsDecimal(parts[0]) || parts[1].empty())
        return false;
    const unsigned long long pid = std::stoull(std::string(parts[0]));
    if (pid > 0xFFFFFFFFull)
        return false;
    out.pid = static_cast<uint32_t>(pid);
    out.executable = std::string(parts[1]);
    out.title = std::string(rest);
    return true;
}

std::vector<WindowFact> RankProgramWindows(std::vector<WindowFact> facts, uint32_t self_pid, uint32_t parent_pid,
                                           std::wstring_view windows_dir, size_t cap, size_t& total) {
    std::map<uint32_t, WindowFact> largest;
    for (WindowFact& fact : facts) {
        if (fact.pid == 0 || fact.pid == self_pid || fact.pid == parent_pid)
            continue;
        if (fact.image.empty() || fact.title.empty() || fact.area <= 0)
            continue;
        if (IsInside(fact.image, windows_dir))
            continue;
        auto found = largest.find(fact.pid);
        if (found == largest.end() || fact.area > found->second.area)
            largest[fact.pid] = std::move(fact);
    }
    std::vector<WindowFact> ranked;
    ranked.reserve(largest.size());
    for (auto& entry : largest)
        ranked.push_back(std::move(entry.second));
    std::sort(ranked.begin(), ranked.end(), [](const WindowFact& left, const WindowFact& right) {
        return left.area != right.area ? left.area > right.area : left.pid < right.pid;
    });
    total = ranked.size();
    if (ranked.size() > cap)
        ranked.resize(cap);
    return ranked;
}

AgentWindowOps::AgentWindowOps(AgentWindowOpsOptions options) : options_(std::move(options)) {}

void AgentWindowOps::Install(AgentService& service) {
    service.SetHandler(AgentOp::ListWindows, [this](const AgentFrame& request) { return ListWindows(request); });
}

AgentFrame AgentWindowOps::ListWindows(const AgentFrame& request) {
    std::vector<WindowFact> facts = options_.enumerate ? options_.enumerate() : std::vector<WindowFact>{};
    size_t total = 0;
    const std::vector<WindowFact> ranked = RankProgramWindows(std::move(facts), options_.self_pid, options_.parent_pid,
                                                              options_.windows_dir, kMaxWindowEntries, total);
    AgentFrame reply;
    reply.request_id = request.request_id;
    reply.op = request.op;
    reply.status = AgentStatus::Ok;
    size_t dropped = 0;
    for (const WindowFact& fact : ranked) {
        AgentWindowRecord record;
        record.pid = fact.pid;
        if (!WideToUtf8(fact.image, record.executable) || !WideToUtf8(fact.title, record.title)) {
            ++dropped;
            continue;
        }
        std::string text = FormatWindowRecord(record);
        if (text.size() > kMaxWindowRecordBytes) {
            ++dropped;
            continue;
        }
        reply.strings.push_back(std::move(text));
    }
    reply.fields.push_back(static_cast<int64_t>(total - dropped));
    // One line when the count changes, never a title or a path: what a person has open is not the log's business.
    const std::string summary = std::to_string(total) + " programs, " + std::to_string(reply.strings.size()) +
                                " listed" + (dropped ? ", " + std::to_string(dropped) + " not encodable" : "");
    const auto verdict = count_gate_.Observe("count", summary, static_cast<int64_t>(GetTickCount64()));
    if (verdict && options_.log)
        options_.log(0, "[WebUI.Agent] list_windows: " + summary + ::ce::frontend::SuppressedNote(verdict.suppressed));
    return reply;
}

namespace {

std::wstring KnownFolder(REFKNOWNFOLDERID id) {
    PWSTR raw = nullptr;
    std::wstring path;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_DONT_VERIFY, nullptr, &raw)) && raw)
        path = raw;
    CoTaskMemFree(raw);
    return path;
}

// DwmGetWindowAttribute, resolved from System32 at run time: the agent links no DWM import library, and a window the
// shell keeps cloaked (a suspended packaged app, another virtual desktop's window) is not one a person sees.
using DwmGetWindowAttributeFn = HRESULT(WINAPI*)(HWND, DWORD, PVOID, DWORD);
constexpr DWORD kDwmCloaked = 14;  // DWMWA_CLOAKED

struct EnumState {
    std::vector<WindowFact>* facts = nullptr;
    DwmGetWindowAttributeFn dwm_attribute = nullptr;
};

BOOL CALLBACK CollectWindow(HWND window, LPARAM context) {
    auto* state = reinterpret_cast<EnumState*>(context);
    if (!IsWindowVisible(window) || GetWindow(window, GW_OWNER) != nullptr)
        return TRUE;
    if ((GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) != 0)
        return TRUE;
    DWORD cloaked = 0;
    if (state->dwm_attribute && SUCCEEDED(state->dwm_attribute(window, kDwmCloaked, &cloaked, sizeof(cloaked))) &&
        cloaked != 0)
        return TRUE;
    wchar_t title[512] = {};
    if (GetWindowTextW(window, title, static_cast<int>(sizeof(title) / sizeof(title[0]))) <= 0)
        return TRUE;
    RECT rect{};
    if (!GetWindowRect(window, &rect))
        return TRUE;
    WindowFact fact;
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    fact.pid = pid;
    fact.title = title;
    fact.area = static_cast<int64_t>(rect.right - rect.left) * static_cast<int64_t>(rect.bottom - rect.top);
    if (HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        wchar_t image[MAX_PATH * 4] = {};
        DWORD length = static_cast<DWORD>(sizeof(image) / sizeof(image[0]));
        if (QueryFullProcessImageNameW(process, 0, image, &length))
            fact.image.assign(image, length);
        CloseHandle(process);
    }
    state->facts->push_back(std::move(fact));
    return TRUE;
}

}  // namespace

AgentWindowOpsOptions AgentWindowDefaults(uint32_t parent_pid) {
    AgentWindowOpsOptions options;
    options.enumerate = []() {
        std::vector<WindowFact> facts;
        EnumState state;
        state.facts = &facts;
        HMODULE dwm = LoadLibraryExW(L"dwmapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (dwm)
            state.dwm_attribute =
                reinterpret_cast<DwmGetWindowAttributeFn>(GetProcAddress(dwm, "DwmGetWindowAttribute"));
        EnumWindows(CollectWindow, reinterpret_cast<LPARAM>(&state));
        if (dwm)
            FreeLibrary(dwm);
        return facts;
    };
    options.self_pid = GetCurrentProcessId();
    options.parent_pid = parent_pid;
    options.windows_dir = KnownFolder(FOLDERID_Windows);
    return options;
}

}  // namespace ce::frontend::agent
