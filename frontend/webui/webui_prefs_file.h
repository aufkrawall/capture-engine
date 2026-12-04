// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The file-backed preferences store (llm-wiki/webui.md, invariant 5.7): %LOCALAPPDATA%\CaptureEngine\
// webui_prefs.json, written atomically so a crash mid-save cannot leave a half document behind.

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "frontend/webui/webui_prefs.h"

namespace ce::frontend::webui {

// 0 = info, 1 = warning, 2 = error, as the server's log sink.
using PreferencesLog = std::function<void(int32_t level, const std::string& line)>;

// "" resolves the default directory; an explicit path exists for tests and for a future portable build. A read
// or write that fails is logged once per distinct failure ("[WebUI] prefs read failed: ..."), repeats are counted
// on the next line, and the first success after a failure says so. A missing file is the first run, not a failure.
std::unique_ptr<PreferencesStore> MakeFilePreferencesStore(std::string directory, PreferencesLog log = {});
// The directory the default store uses, without a trailing separator.
std::string DefaultPreferencesDirectory();

}  // namespace ce::frontend::webui
