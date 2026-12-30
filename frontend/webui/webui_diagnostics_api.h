// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The Settings page's Backup and logs tab, its read-only half (the web UI plan, section 10: "raw config.ini (read-only),
// logs, 'Copy diagnostic summary' (redacted)"). The routes are webui_diagnostics_routes.cpp, the page js/diagnostics.js.
//
//  GET /api/v1/diagnostics/config
//      The settings file's own bytes, as text/plain; charset=utf-8. The desktop-user agent opens it - the file is
//      admitted to it for reading only (AgentRoots::AddFile), its folder never is - so an elevated tray reads exactly
//      what the person could. Comments and spacing are the file's; the page masks the values the schema flags secret.
//      -> 413 config_too_large over kMaxConfigBytes; 404 config_unavailable when the agent refused; 503 no_agent.
//
//  GET /api/v1/diagnostics/logs
//      The session folders under the settings' session-log folder, newest first (a name ending in "YYYYMMDD_HHMMSS" is
//      ordered by that stamp, the rest after them by name), at most kMaxSessions:
//      {"available":true,"truncated":false,"sessions":[{"name":"20261209_101500"}]}
//      {"available":false,"message":"..."}     the runtime names no session-log folder
//
//  GET /api/v1/diagnostics/logs/files?session=<name>
//      {"files":[{"name":"runtime.log","size":N}]}   the text files of one session folder (.log, .txt, .csv, .json)
//
//  GET /api/v1/diagnostics/logs/tail?session=<name>&file=<name>
//      The last kMaxTailBytes of one log file as text/plain, starting at a whole line, with X-CE-Size (the file's
//      length) and X-CE-Cut (1 when the answer starts after the file's first byte). A name is a file name: a separator,
//      "." or "..", or an ending Windows rewrites is 400 invalid_name before the agent is asked.
//
//  GET /api/v1/diagnostics/summary
//      A short text a person can paste into a bug report: the versions, Windows, elevation, the runtime's state, the
//      hooked and recently hooked games, the setup checks, the agent, and every stored global setting - with every value
//      the schema flags secret replaced by "<hidden>", and the account's profile folder, user name and computer name
//      replaced by "%USERPROFILE%", "<user>" and "<computer>" wherever they appear (webui_diagnostics_summary.cpp).
//      The text is built here, not in the page, so the redaction has one owner and a test.
//
//  GET /api/v1/diagnostics/sensor_times
//      How long each sensor takes to answer: the document of ce_sensors_read_times (include/cengine/cengine.h) as it is.
//      Asking also keeps the sensors helper reading for a few seconds without a game, so a page asks only while a person
//      watches. HEAD does not. -> 503 unavailable when the runtime does not answer.
//
//  POST /api/v1/diagnostics/page_problem   {"detail":"..."}
//      Why a load of the page failed or had to be repeated (js/load_guard.js), for one line of the runtime log: the server
//      sees a page that never connects, but not why. At most kMaxProblemBytes of it are kept, and kMaxProblems lines a
//      session. {"logged":true}
//
// The log and config reads go through the agent (webui_agent_reads.h); the summary needs none. Every answer carries
// Cache-Control: no-store (the server's rule for /api/*).

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace ce::frontend::webui::diagnostics_api {

constexpr std::string_view kConfigPath = "/api/v1/diagnostics/config";
constexpr std::string_view kLogsPath = "/api/v1/diagnostics/logs";
constexpr std::string_view kLogFilesPath = "/api/v1/diagnostics/logs/files";
constexpr std::string_view kLogTailPath = "/api/v1/diagnostics/logs/tail";
constexpr std::string_view kSummaryPath = "/api/v1/diagnostics/summary";

constexpr std::string_view kSensorTimesPath = "/api/v1/diagnostics/sensor_times";
constexpr std::string_view kPageProblemPath = "/api/v1/diagnostics/page_problem";

constexpr size_t kMaxProblemBytes = 400;
constexpr uint32_t kMaxProblems = 20;

constexpr std::string_view kSessionParameter = "session";
constexpr std::string_view kFileParameter = "file";

// A settings file is a few hundred lines; two mebibytes is the import route's own bound for one.
constexpr uint64_t kMaxConfigBytes = 2ull * 1024ull * 1024ull;
// What one log view shows: enough to read the last minutes of a session, small enough for one answer on the loop.
constexpr uint64_t kMaxTailBytes = 256ull * 1024ull;
constexpr size_t kMaxSessions = 64;
constexpr size_t kMaxFiles = 64;
constexpr size_t kMaxNameBytes = 255;

constexpr std::string_view kTextContentType = "text/plain; charset=utf-8";
constexpr std::string_view kHiddenValue = "<hidden>";

constexpr std::string_view kInvalidNameCode = "invalid_name";
constexpr std::string_view kNoAgentCode = "no_agent";
constexpr std::string_view kNotImplementedCode = "not_implemented";
constexpr std::string_view kUnavailableCode = "unavailable";
constexpr std::string_view kUnreadableCode = "unreadable";
constexpr std::string_view kConfigTooLargeCode = "config_too_large";

}  // namespace ce::frontend::webui::diagnostics_api
