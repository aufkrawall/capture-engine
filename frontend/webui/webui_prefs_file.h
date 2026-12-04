// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The file-backed preferences store (llm-wiki/webui.md, invariant 5.7): %LOCALAPPDATA%\CaptureEngine\
// webui_prefs.json, written atomically so a crash mid-save cannot leave a half document behind.

#include <memory>
#include <string>

#include "frontend/webui/webui_prefs.h"

namespace ce::frontend::webui {

// "" resolves the default directory; an explicit path exists for tests and for a future portable build.
std::unique_ptr<PreferencesStore> MakeFilePreferencesStore(std::string directory);
// The directory the default store uses, without a trailing separator.
std::string DefaultPreferencesDirectory();

}  // namespace ce::frontend::webui
