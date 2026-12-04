// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The packed web UI bundle lives in the executable's resource section (llm-wiki/webui.md, invariant 10).
#include "frontend/webui/webui_server.h"

#include "frontend/webui/webui_resources.h"

#include <windows.h>

namespace ce::frontend::webui {

bool LoadAssetBundleFromResource(AssetBundle& bundle, std::string& error) {
    // RT_RCDATA is the integer 10; mingw spells the macro narrow, and FindResourceW wants the wide form.
    const LPCWSTR resource_type = MAKEINTRESOURCEW(10);
    HRSRC resource = FindResourceW(nullptr, MAKEINTRESOURCEW(IDR_WEBUI_BUNDLE), resource_type);
    if (!resource) {
        error = "the web UI bundle is missing from this build";
        return false;
    }
    const DWORD size = SizeofResource(nullptr, resource);
    if (size == 0) {
        error = "the web UI bundle is empty";
        return false;
    }
    HGLOBAL loaded = LoadResource(nullptr, resource);
    if (!loaded) {
        error = "the web UI bundle could not be loaded";
        return false;
    }
    const void* data = LockResource(loaded);
    if (!data) {
        error = "the web UI bundle could not be read";
        return false;
    }
    // Resource memory is read-only and stays mapped for the process lifetime; the bundle keeps its own copy
    // anyway, so a page served later cannot outlive what it points into.
    std::string packed(static_cast<const char*>(data), static_cast<size_t>(size));
    if (!bundle.Parse(std::move(packed), error))
        return false;
    if (bundle.empty()) {
        error = "the web UI bundle has no assets";
        return false;
    }
    return true;
}

}  // namespace ce::frontend::webui
