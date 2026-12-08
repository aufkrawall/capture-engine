// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The Games page's wire contract: the one place the routes (webui_games_routes.cpp) and the page
// (assets/js/games.js) agree on, as webui_camera_api.h does for the camera preview.
//
//  GET  /api/v1/games
//      The cached installed-game scan and the profiles the settings hold, in one document. It never walks: the scan
//      the desktop-user agent already made is what a redraw shows, because a walk reads a machine's folders and a
//      page load must not set that in motion (the loop thread would serve nothing else meanwhile). A process that has
//      not scanned answers `"state":"never_scanned"` with generation 0.
//
//      {"state":"never_scanned|cached|stopped|no_agent",
//       "sentence":"<one sentence, or empty when there is nothing to say>",
//       "stop":"none|stop_requested|time_budget|file_budget|directory_budget|entry_budget",
//       "generation":N, "total":N, "truncated":false, "profilesAvailable":true,
//       "profiles":[{"name":"...","selectors":["..."],"process":"...","window_title":"...",
//                    "launch":"...","injection":"safe|injected","overrides":N}],
//       "games":[{"name":"...","executable":"...","selector":"...","launcher":"steam","safety":"none|safe",
//                 "marker":"...","sentence":"...","profile":"<name>"|null}]}
//
//      Every game field is the scan's own: the display name a store wrote, the absolute executable, the selector a
//      profile's `process=` line takes, the launcher it came from, the anti-cheat suggestion (`safe` is the only one
//      this build makes), the marker file the walk met and the sentence the marker table words for it. `profile` is the
//      name of the profile whose selector names this game's process - the join a person reads as "this game is set up"
//      and the launch action needs - and null when no profile names it. `profiles` are the snapshot's own entries, in
//      the file's order, and `overrides` counts what the profile overrides itself. `profilesAvailable` false is a
//      runtime with no settings store: the games are still listed, and the page says profiles cannot be read.
//      `state` is one of four things a page must word differently: nothing has been looked for yet (`never_scanned`),
//      the agent is not running (`no_agent`, and then no game is listed because nothing could be asked), the pass that
//      produced the list stopped at a budget (`stopped`, with `stop` naming it), or it finished (`cached`). `total` is
//      how many games the scan lists, which is what tells "nothing found" from "nothing looked for"; `generation` is
//      the scan the list was built from (0 = no scan cached). `truncated` true means the list is longer than one
//      document carries and this answer holds the first `kMaxGames` of it.
//
//  POST /api/v1/games/rescan
//      The one request that walks: it asks the agent for a fresh scan and answers the same document as the listing.
//      Nothing else in the API starts a scan, so a page cannot make the machine walk by redrawing.
//
//  POST /api/v1/games/choose
//      The Add game flow's first half, with no body: the desktop-user agent shows its folder picker, the route ranks
//      the folder's executable with the same rules the scan uses (find_game_executable), and the answer is the preview
//      the page shows before a person commits.
//      -> 200 {"cancelled":true}                                    the person closed the picker
//      -> 200 {"cancelled":false,"found":true,"folder":"...","executable":"...","selector":"...","name":"...",
//              "launch":"\"<the executable, quoted>\"","safety":"none|safe","marker":"...","sentence":"..."}
//      -> 200 {"cancelled":false,"found":false,"folder":"...","message":"<the ranking's own sentence>"}
//         A folder the ranking cannot name an executable in is an answer about the folder, not a failure: the page
//         shows the folder and the sentence, and the person picks another one.
//      `name` is the profile name the page puts in its field: the folder's own name, filtered by the rules config.ini
//      section headers obey and made unique against the profiles that exist (webui_ini_names.h). `launch` is the line
//      the add would write, so the preview shows exactly that. The picker starts in the folder the settings resolve for
//      recordings: a start folder is admitted against the agent's roots, and those are the folders a page may name.
//
//  POST /api/v1/games/add
//      Creates one profile through the settings editor's own write path - the runtime's `ce_settings_begin/set/commit`
//      behind `RuntimeFacade::ApplySettings`, so no second way to write the settings file appears, and the commit
//      validates the change exactly as an API client's does.
//      {"base_revision":N,"name":"<what the person typed>","executable":"<absolute program path>","safety":"safe|none"}
//      -> 200 {"name":"<the profile that was written>","revision":R,"request":Q}
//      -> 409 {"error":"already_added","message":"..."}     a profile already names this game's process
//      -> 409 {"error":"conflict","message":"...","revision":R}   the settings moved: reload and add again
//      -> 422 {"error":"refused","message":"<why nothing was written>"}
//      -> 503 {"error":"unavailable","message":"..."}         the runtime has no settings store
//      The profile is written as `[Profile.<name>]` with `process` (the executable's own file name, which is what the
//      loader matches a target by), `launch` (the executable as one quoted program - left out when `executable` is a
//      bare file name, as a recently detected process is, because a name alone is not a program Windows can start), and - when `safety` is `safe` -
//      `video_capture=wgc` and `dll_injection=never`, the conservative capture route the scan suggests for a game whose
//      folder carries an anti-cheat marker (captureengine/config.ini.template, "ANTI-CHEAT SAFETY"). `name` is put
//      through the profile-name rules and made unique, so a name that is taken becomes "<name> 2" instead of a
//      refusal, and the answer carries the name that was written. `safety` is the preview's own claim carried back:
//      this route writes a profile that never loads CaptureEngine into the game, which is safe for any game.
//      Nothing here starts a program; a launch goes through `POST /api/v1/commands/target/launch` with the profile's
//      own `launch` text, which is the route that decides who performs it.
//
//  GET /api/v1/games/recent
//      "Recently detected": the processes the runtime hooked recently, newest first (ce_runtime_get_recent_targets, at
//      most 32), with no agent involved. The runtime knows a process by its image name only, so an add from here
//      carries that name and writes a profile with no `launch` line (see POST add).
//      -> 200 {"targets":[{"process":"Game.exe","pid":N,"graphicsApi":"D3D12","frameGeneration":"none",
//              "injected":true,"profile":"<name>"|null}]}
//      `profile` is the profile whose selector names that process, by the same join the installed list uses.
//
//  GET /api/v1/games/running
//      "Running windows": the programs with a window on the desktop, asked of the desktop-user agent (list_windows,
//      frontend/agent/agent_windows.h), largest window first. Each carries the anti-cheat suggestion the agent made for
//      the program's own folders, so an add proposes the same conservative profile an installed game gets.
//      -> 200 {"state":"listed|no_agent","sentence":"...","total":N,"truncated":false,
//              "windows":[{"title":"...","executable":"C:\...\game.exe","selector":"game.exe","pid":N,
//                          "safety":"none|safe","marker":"...","sentence":"...","profile":"<name>"|null}]}
//      -> 501/503 as the rescan answers an agent that has no body or refused
//
// Every answer is JSON with `Content-Type: application/json; charset=utf-8` and `Cache-Control: no-store` (the server
// adds the second), and every mutating method needs `X-CE-CSRF`, which the request gate has already checked. Errors use
// the router's uniform document {"error":"<code>","message":"<one sentence>"}, and every one of those sentences is
// something a page shows as it stands.
//
// The agent's answers, mapped once (the same statuses the launch route maps):
//      Unavailable   no agent is running (the session's own sentence, which names a refused start's reason)
//      -> listing: `state` no_agent with that sentence; rescan and choose: 503 <kAgentUnavailableCode>
//      NotImplementedInThisBuild   this build has no body for the op -> 501 <kAgentNotImplementedCode>
//      Refused, Internal           answered, and the sentence is the agent's -> 503 <kAgentFailedCode>
// A reply this build cannot read (a page of the wrong shape, a cursor that does not advance) is the route's own 500:
// that is a protocol mismatch between two builds, not something a person can act on.

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "frontend/webui/webui_settings_api.h"

namespace ce::frontend::webui::games_api {

inline constexpr std::string_view kListPath = "/api/v1/games";
inline constexpr std::string_view kRescanPath = "/api/v1/games/rescan";
inline constexpr std::string_view kChoosePath = "/api/v1/games/choose";
inline constexpr std::string_view kAddPath = "/api/v1/games/add";
inline constexpr std::string_view kRemovePath = "/api/v1/games/remove";
inline constexpr std::string_view kRecentPath = "/api/v1/games/recent";
inline constexpr std::string_view kRunningPath = "/api/v1/games/running";
inline constexpr std::string_view kStateListed = "listed";

// How many games one document carries. The scan itself is bounded (discovery_budget.h: 512 files, 1024 directories,
// 32768 entries), so a list longer than this is a machine whose stores name more games than a page shows at once; the
// answer says `truncated` rather than leaving the page to believe it has the whole list. Each game costs at most
// 8 * kMaxStrings bytes of write buffer below, and the loop that fills it asks the agent at most kMaxPages times.
inline constexpr size_t kMaxGames = 512;
// The pages one document may take: a page carries at least one game, so kMaxGames pages cover the list, and the rest is
// slack for a scan that another request replaced mid-read (each restart costs one request).
inline constexpr size_t kMaxPages = kMaxGames + 16;

// Body limits: an add carries a name, a program path and one word. The value bound is the settings API's own, because
// the change set it builds must fit that contract.
inline constexpr size_t kMaxBodyBytes = 64 * 1024;
inline constexpr size_t kMaxValueBytes = settings_api::kMaxValueBytes;

// The stable names the page reads (`launcher`, `safety`, `stop`) and the codes it branches on. The safety values are
// the agent's own words for SafetySuggestion (discovery_markers.h); "none" is a game the walk met no marker for, which
// is not a claim that it is unprotected.
inline constexpr std::string_view kNoSuggestion = "none";
inline constexpr std::string_view kSafeSuggestion = "safe";

// The states the listing's document can hold besides a stopped pass ("stopped").
inline constexpr std::string_view kStateNeverScanned = "never_scanned";
inline constexpr std::string_view kStateCached = "cached";
inline constexpr std::string_view kStateStopped = "stopped";
inline constexpr std::string_view kStateNoAgent = "no_agent";

// The refusal codes.
inline constexpr std::string_view kAgentUnavailableCode = "agent_unavailable";
inline constexpr std::string_view kAgentNotImplementedCode = "agent_not_implemented";
inline constexpr std::string_view kAgentFailedCode = "agent_failed";
inline constexpr std::string_view kInvalidBodyCode = "invalid_body";
inline constexpr std::string_view kAlreadyAddedCode = "already_added";
inline constexpr std::string_view kConflictCode = "conflict";
inline constexpr std::string_view kRefusedCode = "refused";
inline constexpr std::string_view kUnavailableCode = "unavailable";

}  // namespace ce::frontend::webui::games_api
