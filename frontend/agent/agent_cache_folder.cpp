// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The web UI's cache folder names (see agent_cache_folder.h for why there is exactly one place that spells them).
#include "frontend/agent/agent_cache_folder.h"

#include <windows.h>
#include <objbase.h>
#include <shlobj.h>

#include <string>
#include <string_view>

namespace ce::frontend::agent {

std::wstring DefaultWebUiCacheFolder(std::wstring_view leaf) {
    // The known folder is resolved for this process's own token, which is the whole point: the agent runs as the
    // desktop user, so this is that person's LOCALAPPDATA and not the elevated tray's.
    PWSTR local_app_data = nullptr;
    std::wstring root;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &local_app_data)) &&
        local_app_data != nullptr && local_app_data[0] != L'\0') {
        root.assign(local_app_data);
    }
    if (local_app_data != nullptr)
        CoTaskMemFree(local_app_data);
    if (root.empty()) {
        // A session whose known folders do not resolve still has the variable, and a cache is worth a second attempt.
        wchar_t buffer[MAX_PATH] = {};
        const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", buffer, MAX_PATH);
        if (length > 0 && length < MAX_PATH)
            root.assign(buffer, length);
    }
    if (root.empty())
        return {};
    if (root.back() != L'\\' && root.back() != L'/')
        root.push_back(L'\\');
    root.append(L"CaptureEngine\\webui_cache\\");
    root.append(leaf);
    return root;
}

std::wstring DefaultSegmentCacheRoot() {
    return DefaultWebUiCacheFolder(L"segments");
}

}  // namespace ce::frontend::agent
