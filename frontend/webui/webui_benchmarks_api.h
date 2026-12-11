// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The Benchmarks page's wire contract: the one place the routes (webui_benchmarks_routes.cpp) and the page
// (assets/js/benchmarks.js) agree on (the web UI plan, section 13 slice 3).
//
//  GET /api/v1/benchmarks
//      The reports the benchmarks folder holds, newest name first is the page's own business: this answer keeps the
//      order the desktop-user agent's folder listing has, and a page that wants a different one sorts it. The folder
//      is the one the settings resolve (`SettingsPaths::benchmark_dir`), never one a query names, so this address
//      cannot be pointed at another folder.
//
//      {"available":true,"folder":"benchmarks","truncated":false,
//       "reports":[{"name":"TestGame_2026-12-01_10-00-00.html","size":48123}]}
//      {"available":false,"message":"..."}      the runtime answered no settings paths: nothing to list
//
//      `name` is the file's own name - no folder and no path reaches the page, which is why a report is asked for by
//      name (`GET .../report?name=`) rather than by the path a listing would have to carry. `size` is the byte count
//      the listing reported. `truncated` true means the folder holds more reports than one document carries and this
//      answer is the first `kMaxListedReports` of them. `missing` true (absent otherwise) means the folder does not
//      exist yet - the agent's refusal carried AgentRefusalCode::NotFound - and `reports` is empty: the runtime creates
//      the folder with the first report, so the page shows an empty state rather than the failed open's sentence.
//      -> 501 {"error":"not_implemented"}       this build's agent has no folder listing
//      -> 502 {"error":"benchmarks_unreadable"} the agent answered a frame this route cannot read
//      -> 503 {"error":"no_agent"}              no desktop-user agent is running to list it
//      -> 409 {"error":"benchmarks_unavailable"} the agent refused the folder (its sentence says which rule)
//
//  GET /api/v1/benchmarks/report?name=<file name>
//      One report's bytes, exactly as the file holds them: the desktop-user agent opens the file (open_for_read), the
//      tray reads the handle it duplicates out of the agent's process, and the body is that read. The answer is
//      `text/plain; charset=utf-8` and never `text/html`: a report is a document the runtime wrote out of a game's
//      name and a person's profile text, and this server never serves user-written markup from its own origin
//      (invariant 5). The page offers the file itself (`download`) to open from disk.
//
//        -> 200 text/plain; charset=utf-8      the file's bytes, unrewritten
//        -> 400 {"error":"invalid_path"}       no name, an empty one, one over kMaxNameBytes, a separator, "." or
//                                             "..", or a trailing dot or space - the spellings Windows would resolve
//                                             somewhere else than the text says
//        -> 415 {"error":"unsupported_type"}   a name that is not a `.html` report
//        -> 413 {"error":"report_too_large"}   a report over kMaxReportBytes; the sentence names its size
//        -> 404 {"error":"report_unavailable"} the agent refused the open (no path of it in the sentence)
//        -> 500 {"error":"report_read_failed"} the file changed under the read, or the kernel refused it
//        -> 501/502/503                        as the listing above
//
//  POST /api/v1/benchmarks/open?name=<file name>
//      Opens the report file itself in the program Windows uses for it - the person's browser - through the desktop-user
//      agent (open_external), so the standalone report is one press away while this server still never serves its markup.
//      The name is held to the same rules as the read above.
//
//        -> 200 {"name":"<file name>"}         handed to the shell
//        -> 400/415                             as the read above
//        -> 409 {"error":"open_refused"}       the agent or the shell refused it
//        -> 501/502/503                        as the listing above
//
// No address reads a settings file, opens an edit, starts a capture or walks a folder: the listing is one folder
// read in the agent (at most kMaxFolderPages pages of the agent's own bound), the report is one ReadFile of at most
// kMaxReportBytes from a handle the agent leased, and the request gate's per-session cookie is what admits both.

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "frontend/agent/agent_protocol.h"

namespace ce::frontend::webui::benchmarks_api {

// The three paths, complete: the page builds its addresses from these and never from a literal of its own.
constexpr std::string_view kListPath = "/api/v1/benchmarks";
constexpr std::string_view kReportPath = "/api/v1/benchmarks/report";
constexpr std::string_view kOpenPath = "/api/v1/benchmarks/open";

// The one query parameter the report address takes.
constexpr std::string_view kNameParameter = "name";

// What a report's name has to end in, and what this address answers for any report whatever the file's extension
// says about its own content type.
constexpr std::string_view kReportSuffix = ".html";
constexpr std::string_view kReportContentType = "text/plain; charset=utf-8";

// One report is a text document: the writer emits about 20 numbers per recorded frame, so a ten-minute run at 60 Hz
// is a few megabytes. Eight mebibytes bounds one answer's body and one ReadFile on the loop thread, and a larger
// report is refused with its size rather than cut.
constexpr uint64_t kMaxReportBytes = 8ull * 1024ull * 1024ull;
// A name is bounded by the protocol's own bound, and by the same 1024 bytes the agent's other name-carrying records
// use: a query that no report could satisfy is refused before the agent is asked anything.
constexpr size_t kMaxNameBytes = agent::kMaxNameBytes;
// The listing's bound: entries per page is the agent's own (kMaxStrings - 1, so a page can always be encoded), pages
// is this route's, and the report count is what one document carries. Nine pages of fifteen entries is 135, enough
// for the 128 reports with one page of slack; a folder past it answers `truncated` instead of reading for longer.
constexpr int64_t kFolderPageEntries = 15;
// A page is the agent's own bound: one string per entry plus the folder they came from (agent_protocol.h's
// kMaxStrings).
static_assert(static_cast<size_t>(kFolderPageEntries) == agent::kMaxStrings - 1,
              "a folder page is one string per entry plus the folder they came from");
constexpr int kMaxFolderPages = 9;
constexpr size_t kMaxListedReports = 128;

// The stable error codes, one per answer in the contract above.
constexpr std::string_view kInvalidPathCode = "invalid_path";
constexpr std::string_view kUnsupportedTypeCode = "unsupported_type";
constexpr std::string_view kReportTooLargeCode = "report_too_large";
constexpr std::string_view kReportUnavailableCode = "report_unavailable";
constexpr std::string_view kReportReadFailedCode = "report_read_failed";
constexpr std::string_view kBenchmarksUnavailableCode = "benchmarks_unavailable";
constexpr std::string_view kBenchmarksUnreadableCode = "benchmarks_unreadable";
// Shared with the Library's serve paths and the Games page's listing: one code for "the agent is not running",
// because a page reads that state the same way wherever it meets it.
constexpr std::string_view kNoAgentCode = "no_agent";
constexpr std::string_view kNotImplementedCode = "not_implemented";

}  // namespace ce::frontend::webui::benchmarks_api
