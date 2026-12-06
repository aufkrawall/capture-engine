// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// JSON string writing for the settings documents the API 2.3 writers publish (llm-wiki/library/03 "Settings").
//
// The text these documents carry comes from config.ini, which the user edits in any editor: a value can hold a
// quote, a backslash or a tab, and a file saved in another encoding can hold bytes that are not UTF-8 at all. JSON
// can carry neither raw, so every string of a settings document goes through AppendJsonString: it escapes what RFC
// 8259 requires and replaces each byte that is not part of a well-formed UTF-8 sequence with U+FFFD, so a
// hand-edited or broken settings file can never turn the document into something a JSON reader refuses.

#include <string>
#include <string_view>

namespace ce::config {

// Appends `text` as one JSON string literal, the surrounding quotes included.
void AppendJsonString(std::string& out, std::string_view text);

}  // namespace ce::config
