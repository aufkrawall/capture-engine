// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The production RuntimeFacade over the public C API (llm-wiki/webui.md, invariant 2). Kept out of
// webui_runtime_facade.h so the unit tests - which link the fake - never pull in cengine.h.

#include <memory>
#include <string>

#include "frontend/webui/webui_runtime_facade.h"
#include "include/cengine/cengine.h"

namespace ce::frontend::webui {

// The returned facade keeps the raw handle and answers every call with what the C ABI reports; a destroyed
// runtime makes GetStatus return false, which the server renders as "stopped".
// `settings_file` is the file "Open settings file" opens (empty: the action is unavailable).
std::unique_ptr<RuntimeFacade> MakeCapiRuntimeFacade(ce_runtime_t* runtime, std::wstring settings_file);

}  // namespace ce::frontend::webui
