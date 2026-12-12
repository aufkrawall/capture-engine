// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "webui_running_programs.h"

#include <windows.h>
#include <tlhelp32.h>

#include "webui_games_internal.h"

namespace ce::frontend::webui {
namespace {

std::string Utf8(const wchar_t* text, DWORD length) {
    if (!text || length == 0)
        return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, text, static_cast<int>(length), nullptr, 0, nullptr, nullptr);
    if (needed <= 0)
        return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, static_cast<int>(length), out.data(), needed, nullptr, nullptr);
    return out;
}

}  // namespace

bool ProgramMatchesProcessPath(const std::string& executable, const std::string& processPath) {
    // The loader's own selector rule (games_detail::SelectorNamesExecutable): a bare name names any process of that
    // name, a path names exactly that file.
    return games_detail::SelectorNamesExecutable(executable, processPath);
}

std::vector<std::string> RunningProcessPaths() {
    std::vector<std::string> paths;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        return paths;
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL more = Process32FirstW(snapshot, &entry); more; more = Process32NextW(snapshot, &entry)) {
        if (entry.th32ProcessID == 0)
            continue;
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID);
        if (!process) {
            // A process this account cannot open still has a name, which is enough for a bare-name profile.
            paths.push_back(Utf8(entry.szExeFile, static_cast<DWORD>(wcslen(entry.szExeFile))));
            continue;
        }
        wchar_t image[MAX_PATH * 2] = {};
        DWORD length = static_cast<DWORD>(std::size(image));
        if (QueryFullProcessImageNameW(process, 0, image, &length))
            paths.push_back(Utf8(image, length));
        else
            paths.push_back(Utf8(entry.szExeFile, static_cast<DWORD>(wcslen(entry.szExeFile))));
        CloseHandle(process);
    }
    CloseHandle(snapshot);
    return paths;
}

bool IsProgramRunning(const std::string& executable, const std::vector<std::string>& processPaths) {
    for (const std::string& path : processPaths) {
        if (!path.empty() && ProgramMatchesProcessPath(executable, path))
            return true;
    }
    return false;
}

}  // namespace ce::frontend::webui
