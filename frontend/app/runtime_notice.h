// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The one wording of the runtime events the app tells the user about: a saved or failed replay clip, a repaired
// recording and a recording that starts again after a crash. The tray shows it as a balloon and writes it to the log. An open page words the same two facts from the
// structured events it receives (`replay`, `recording`: frontend/webui/webui_events.h), so a page is told each of them
// once and this text stays the tray's own. Only the file's leaf name is shown, never its folder.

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
