// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The settings API's wire contract: the one place the routes (webui_settings_routes.cpp) and the page
// (assets/js/store.js, settings_view.js) agree on. Both sides read these names, so a rename cannot reach only one
// of them.
//
// Every answer is JSON with `Content-Type: application/json; charset=utf-8` and `Cache-Control: no-store`, and every
// mutating method needs `X-CE-CSRF` (the request gate). Errors use the router's uniform document
// {"error":"<code>","message":"<sentence>"}. All paths are relative to the session prefix.
//
//  GET  /api/v1/settings/schema
//      The runtime's schema (ce_settings_describe) plus what the page needs to render it:
//      {"revision":N,"schema":[<entry>...]}
//      An entry is what ce_settings_describe writes: section, key, type
//      (bool|int|float_text|string|enum|path|hotkey|list), default, and the optional initial, min, max, values, aliases,
//      flags (profile|anticheat|secret|live|app_restart|game_restart|needs_injection) and depends_on {key, values}.
//
//  GET  /api/v1/settings/snapshot
//      The stored settings and what they resolve to (ce_settings_snapshot):
//      {"revision":N,
//       "values":{"Section.key":"stored text"},
//       "profiles":[{"name":"...","selectors":["..."],"launch":"...","injection":"safe|injected",
//                    "capture":"inherit|inject|wgc|dxgi_dup|none","overrides":{"Section.key":"text"}}],
//       "effective":{"global":{"Section.key":{"value":"...","origin":"default|global|profile"}}, "<profile>":{...}},
//       "audio":[{"kind":"system|microphone|application","state":"recorded|disabled|superseded|no_target",
//                 "section":"SystemAudio.2","process":"...","tracks":[12]}]}
//      "audio" is the routing the loader resolved (common/config/config_audio_routes.h): every audio source section the
//      file names, recorded or not, with the tracks it lands on after the loader's defaults. The Audio page's routing
//      matrix draws from it and never re-derives a default track.
//      A key absent from "values" is not in the file and takes its default. "effective.global" carries every key the
//      schema knows with the origin it resolved to: "default" where the file stores nothing, "global" where it does.
//      A profile's "launch" is the command line that profile's own `launch=` key names, and "" when it names none: it
//      is the profile's own text, never an override of a global setting, and it keeps the quotes the line spells,
//      because a quoted path is one argument of a command. "values" lists that key as it lists every other one - a
//      pair of quotes enclosing the whole value removed - so the two differ by that pair when the command is exactly
//      one quoted run, and the profile entry is the one a launch would read. Its third case is a section the loader
//      made no profile of (no selector, so nothing matches it): the entry still describes the file's section, so
//      "launch" then carries the stored text, and never the command of a section the loader did make a profile of - a
//      profile's name is only the suffix of its header, so a name alone cannot tell [Profile.Game] apart from a
//      legacy [App.Game]. One value names no command in both maps, the empty quote pair (`launch=""`, what a writer
//      writes to clear a string): keeping that pair would turn "no command" into a command of two quote characters
//      that a launch refuses, so the verbatim read answers an empty pair as the empty text, and a pair with anything
//      between it keeps its quotes. Nothing in this contract starts a command.
//      A profile's map carries only what that profile resolves itself - its qualified overrides as "profile", and
//      nothing else - so a key absent from it is one the profile says nothing about: the global answer applies, and
//      "effective.global"'s entry for that address is the one to read. The page renders such a row as inherited.
//
//  POST /api/v1/settings/draft
//      Live preview only: keeps one edit per tab so a slider can move the overlay before Apply.
//      {"profile":"global|global","values":{"Section.key":"text"},"removed":["Section.key"]}
//      -> 200 {"ok":true} | 422 {"diagnostics":[<diagnostic>]}
//
//  POST /api/v1/settings/apply
//      {"base_revision":N,"profile":"global","values":{...},"removed":["Section.key"]}
//      -> 200 {"revision":M,"request":R}   accepted; M is the revision the store holds after the commit, which stays
//                                          N when the change set left the file's text unchanged (the `settings` event
//                                          announces every revision a commit publishes)
//      -> 409 {"error":"conflict","revision":N}   the settings moved since base_revision: reload or re-apply
//      -> 422 {"diagnostics":[<diagnostic>]}      refused; nothing was written
//      -> 503 {"error":"unavailable","message":"..."}   the runtime has no settings store
//
//  POST /api/v1/settings/import_preview
//      {"format":"ini","text":"<the pasted document>"}  (INI only; the page converts JSON itself)
//      -> 200 {"revision":N,"values":{"Section.key":"text"},"diagnostics":[<diagnostic>]}
//
//  GET  /api/v1/settings/paths
//      -> 200 {"config_path":"...","output_dir":"...","replay_dir":"...","screenshot_dir":"...",
//              "benchmark_dir":"...","session_log_dir":"..."}
//
// A diagnostic is {"severity":"error|warning","key":"Section.key","message":"<sentence, shown verbatim on the row>"}.
// The row a diagnostic belongs to is found by its key; a diagnostic without a known key is shown in the apply bar.

#include <cstddef>
#include <string_view>

namespace ce::frontend::webui::settings_api {

inline constexpr std::string_view kSchemaPath = "/api/v1/settings/schema";
inline constexpr std::string_view kSnapshotPath = "/api/v1/settings/snapshot";
inline constexpr std::string_view kDraftPath = "/api/v1/settings/draft";
inline constexpr std::string_view kApplyPath = "/api/v1/settings/apply";
inline constexpr std::string_view kImportPreviewPath = "/api/v1/settings/import_preview";
inline constexpr std::string_view kPathsPath = "/api/v1/settings/paths";
inline constexpr std::string_view kPickFolderPath = "/api/v1/settings/pick_folder";

// The profile name that addresses the global section, in the draft/apply bodies and in `effective`.
inline constexpr std::string_view kGlobalProfile = "global";

// Body limits: a draft or an apply set is a few KiB; a pasted INI may be larger (the plan allows 2 MiB).
inline constexpr size_t kMaxEditBodyBytes = 64 * 1024;
inline constexpr size_t kMaxImportBodyBytes = 2 * 1024 * 1024;

// The longest section or key name and the longest value an edit can carry: the settings API refuses a longer one
// (runtime/api/settings_edit.h), so the routes refuse it first, naming the row and the limit, instead of queueing an
// edit the commit answers without a row to fix.
inline constexpr size_t kMaxNameBytes = 256;
inline constexpr size_t kMaxValueBytes = 4096;

}  // namespace ce::frontend::webui::settings_api
