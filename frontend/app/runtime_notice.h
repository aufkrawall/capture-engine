// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The one wording of the runtime events the app tells the user about: a saved or failed replay clip and a repaired
// recording. The tray shows it as a balloon and the web page as a toast (llm-wiki/webui-plan.md section 5.6), so both
// say the same thing and neither builds its own text. Only the file's leaf name is shown, never its folder.

#include <optional>
#include <string>

#include "include/cengine/cengine.h"

namespace ce::frontend {

struct RuntimeNotice {
    std::string text;    // one line, e.g. "Replay saved: clip.mp4"
    bool error = false;  // a failure: the page shows it as an error toast, the log as a warning
};

// The notice for `event`, or nothing when the event is not one the user is told about.
std::optional<RuntimeNotice> DescribeRuntimeNotice(const ce_event_t& event);

}  // namespace ce::frontend
