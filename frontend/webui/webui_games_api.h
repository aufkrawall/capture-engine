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
//                    "launch":"...","injection":"safe|injected","overrides":N,
//                    "capture":"inherit|inject|wgc|dxgi_dup|none"}],
//       "games":[{"name":"...","executable":"...","selector":"...","launcher":"steam","launch":"...",
//                 "profile":"<name>"|null}]}
//
//      Every game field is the scan's own: the display name a store wrote, the absolute executable, the selector a
//      profile's `process=` line takes, the launcher it came from and how that launcher starts it (empty when starting
//      the executable is enough), which an add carries back as `launch`. Nothing here says whether a game has anti-cheat
//      software or an online mode: no file proves that it has none, so the page warns about injection for every game.
//      `profile` is the name of the profile whose selector names this game's process - the join a person reads as "this game is set up"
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
//      The Add game form's Browse button, with no body: the desktop-user agent shows its file dialog for a program.
//      -> 200 {"cancelled":true}                                    the person closed the dialog
//      -> 200 {"cancelled":false,"executable":"...","name":"...","suggested":"..."|null,"profile":"<name>"|null}
//      `name` is the profile name the page puts in its field: the game folder's own name, filtered by the rules
//      config.ini section headers obey and made unique against the profiles that exist (webui_ini_names.h).
//      `suggested` is the program the scan's ranking would have taken from that folder (find_game_executable) when it is
//      another one, because a game's folder often holds a small program that only starts the game. `profile` is the
//      profile that already names the program.
//
//  POST /api/v1/games/add
//      Creates one profile through the settings editor's own write path - the runtime's `ce_settings_begin/set/commit`
//      behind `RuntimeFacade::ApplySettings`, so no second way to write the settings file appears, and the commit
//      validates the change exactly as an API client's does.
//      {"base_revision":N,"name":"<what the person typed>","executable":"<program path or selector>",
//       "launch":"<start command, optional>","match_path":false,"injection":true|false,
//       "capture":"<one of kCaptureMethods>"}
//      -> 200 {"name":"<the profile that was written>","revision":R,"request":Q,"running":B}
//         `running`: the game is running already, so Capture Engine attaches to it now and misses what it set up
//         before (a Vulkan game's Capture Engine layer, a colour space): the page asks for a restart of the game.
//      -> 400 {"error":"invalid_body","message":"..."}      also for a body without `injection` or `capture`
//      -> 409 {"error":"already_added","message":"..."}     a profile already names this game's selector
//      -> 409 {"error":"conflict","message":"...","revision":R}   the settings moved: reload and try again
//      -> 422 {"error":"refused","message":"<why nothing was written>"}
//      -> 503 {"error":"unavailable","message":"..."}         the runtime has no settings store
//      The profile is written as `[Profile.<name>]` with `process` (by default the executable's own file name, or the
//      full/partial path when `match_path` is true or a relative path selector was entered), `launch` (the body's, else
//      the executable as one quoted program when it is an absolute path), `video_capture` and `dll_injection`.
//      The last two are always written: a profile without `video_capture` records no video at all, and whether Capture
//      Engine loads into a game must not depend on a setting somewhere else. `name` is put through the profile-name
//      rules and made unique, so a name that is taken becomes "<name> 2" instead of a refusal, and the answer carries
//      the name that was written. Nothing here starts a program.
//
//  POST /api/v1/games/add_many
//      The Find games lists' "Add selected": several games with one answer to the injection question, written as one
//      settings commit (`RuntimeFacade::ApplySettingsTogether`), so either every profile is written or none is.
//      {"base_revision":N,"injection":true|false,"capture":"<one of kCaptureMethods>",
//       "games":[{"name":"...","executable":"...","launch":"<optional>"}, ...]}       1 to kMaxAddGames games
//      -> 200 {"added":[{"executable":"...","name":"<the profile written>","running":B}],"skipped":N,"revision":R,
//              "request":Q}   (`running` as for add)
//      -> 400 invalid_body   a body or any one game an add would refuse (nothing is written)
//      -> 409 already_added  every game is set up already;  409 conflict, 422 refused, 503 unavailable as for add
//      Each game becomes exactly the profile POST add would write. A game whose process a profile already names, or that
//      an earlier game of the same request names, is skipped rather than refused (`skipped` counts them): the list a
//      person chose from may be older than the settings. Names are made unique against the profiles and each other.
//
//  POST /api/v1/games/capture
//      Switches how an existing profile captures, with the add's answers (404 "not_found" for an unknown profile):
//      {"base_revision":N,"name":"<profile>","injection":true|false,"capture":"<one of kCaptureMethods>"}
//
//  POST /api/v1/games/edit
//      Updates an existing profile's name, `process` selector (bare `.exe`, partial path, or absolute path) and
//      optional `launch` command (404 "not_found" for an unknown profile, 409 "already_added" for a duplicate target
//      name or selector). When `new_name` differs from `name`, the section is replaced atomically while preserving all
//      stored overrides and settings.
//      {"base_revision":N,"name":"<profile>","new_name":"<profile>","process":"<selector>","launch":"<optional>"}
//
//  POST /api/v1/games/remove
//      {"base_revision":N,"name":"<profile>"}, with the same answers.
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
//      frontend/agent/agent_windows.h), largest window first.
//      -> 200 {"state":"listed|no_agent","sentence":"...","total":N,"truncated":false,
//              "windows":[{"title":"...","executable":"C:\...\game.exe","selector":"game.exe","pid":N,
//                          "profile":"<name>"|null}]}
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
inline constexpr std::string_view kAddManyPath = "/api/v1/games/add_many";
inline constexpr std::string_view kCapturePath = "/api/v1/games/capture";
inline constexpr std::string_view kEditPath = "/api/v1/games/edit";
inline constexpr std::string_view kRemovePath = "/api/v1/games/remove";
inline constexpr std::string_view kRecentPath = "/api/v1/games/recent";
inline constexpr std::string_view kRunningPath = "/api/v1/games/running";
inline constexpr std::string_view kStateListed = "listed";

// How many games one document carries. The scan itself is bounded (discovery_budget.h), so a list longer than this is a machine whose stores name more games than a page shows at once; the
// answer says `truncated` rather than leaving the page to believe it has the whole list. Each game costs at most
// 8 * kMaxStrings bytes of write buffer below, and the loop that fills it asks the agent at most kMaxPages times.
inline constexpr size_t kMaxGames = 512;
// The pages one document may take: a page carries at least one game, so kMaxGames pages cover the list, and the rest is
// slack for a scan that another request replaced mid-read (each restart costs one request).
inline constexpr size_t kMaxPages = kMaxGames + 16;

// Body limits: an add carries a name, a program path and one word. The value bound is the settings API's own, because
// the change set it builds must fit that contract.
inline constexpr size_t kMaxBodyBytes = 64 * 1024;
// How many games one add_many carries: what the transport's 64 KiB body (webui_http.h) holds at the paths a store
// writes, so the page caps its selection at the same number rather than meeting a 413.
inline constexpr size_t kMaxAddGames = 64;
inline constexpr size_t kMaxValueBytes = settings_api::kMaxValueBytes;

// How a profile's video can be captured: the settings' own words for `video_capture`. `inject` needs injection.
inline constexpr std::string_view kCaptureInject = "inject";
inline constexpr std::string_view kCaptureMethods[] = {kCaptureInject, "dxgi_dup", "wgc", "inherit", "none"};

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
