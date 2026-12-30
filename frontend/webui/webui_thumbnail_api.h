// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The Library page's thumbnail contract: the one place the route (webui_thumbnail_routes.cpp) and the page
// (assets/js/library.js) agree on, as webui_camera_api.h does for the camera preview.
//
//  GET  /api/v1/library/thumbnail?path=<absolute path>&width=<pixels>&height=<pixels>&mtime=<milliseconds>&v=<version>&retry=1
//      One picture for one media file: the shell's own thumbnail, or the file's nearest keyframe when the shell has
//      none, built by the desktop-user agent and cached in the person's own
//      `%LOCALAPPDATA%\CaptureEngine\webui_cache\thumbs` (agent_thumbnail_cache.h holds the key, the cap and the
//      order).
//      -> 200 image/png                       `X-CE-Width`/`X-CE-Height`, and a cache rule that depends on `v` (below)
//      -> 200 image/jpeg                      the picture's own size, which is what the box below fits it into
//      -> 404 {"error":"not_found"}           the agent refused: a file outside its roots, a link, a folder, a file
//      that
//                                             is no longer there, or one neither Windows nor this build can picture
//      -> 400 {"error":"invalid_request"}     no `path`, a `path` over the bound, a number that is not one, a width or
//      a
//                                             height above 4096 pixels
//      -> 409 {"error":"in_progress"}         a file the runtime may still be writing (webui_library_api.h
//                                             `inProgress`): no agent is asked, no picture is built
//      -> 405 method_not_allowed              anything but GET or HEAD
//      -> 501 {"error":"agent_not_implemented"}   this build has no thumbnail body
//      -> 502 {"error":"agent_failed"}        the agent's own failure (a cache folder it could not create, a picture it
//                                             could not write), or an answer this build cannot serve: a size or a type
//                                             the contract does not have, or a path outside the tray's own cache folder
//      -> 503 {"error":"agent_unavailable"}   no desktop-user agent is running
//      -> 503 {"error":"not_ready"}           the picture takes longer than this route waits (kMaxQuestions). The agent
//                                             finishes it all the same, so a later request finds it in the cache
//
//      `path` is the absolute path of the recording, as the listing carried it. It is not resolved by this route: the
//      agent admits it exactly as it admits every other path, and a path outside the folders the settings name is its
//      refusal. This route never opens the recording - it opens the picture the agent wrote.
//
//      `width` is the tile's width, or the screen's for an opened recording. The agent clamps it to the widths it
//      stores (96, 160, 320, 960, 1920, 2560, 3840, the nearest of them that does not exceed the request) and
//      answers the picture's own size in the headers, so a page that asks for 300 gets a 160-wide picture and reads its real width instead of assuming one. `height` is the
//      box's height: absent or 0 means a square box the width's own size, and the picture keeps its own aspect inside
//      it, so a 16:9 frame answers 320x180. `mtime` is the last write time the listing knows; it is a hint the agent
//      compares with the file (a disagreement is one log line, and the answer is always built for the file as it is),
//      so a page cannot make an answer stale by sending an old one.
//
//      `v` is the page's own word for the version of the file, and it is what decides how long a browser keeps the
//      picture. Without it the address names only a path, a re-recorded clip can stand there tomorrow, and the answer
//      is good for a minute (`kCacheControl`). With `v` equal to a `mtime` that is known, the address changes with the
//      file, so the answer is kept for a day without asking again (`kVersionedCacheControl`). `private` keeps a shared
//      cache out of a per-session answer, and the session prefix in the address ends the entry's use with the session.
//
//      `retry=1` is somebody pressing Refresh: a file the agent remembers as having no picture is looked at again
//      instead of being refused from memory for ten minutes. Anything else is no retry.
//
// The agent's answers, mapped once (the same statuses the launch and Games routes map, with the one difference this
// route needs): Refused is a 404, because every refusal the agent words for this op is about the file - it is not
// there, it is not one of the folders, it is a link, or it has no picture. Internal is a 502, because that is this
// process saying it could not build the picture at all, which is not something a person can act on by choosing another
// file. Unavailable is 503, NotImplementedInThisBuild is 501, and a reply whose shape or size this build cannot honour
// is the route's own 502 rather than a sentence invented for the agent.

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "frontend/agent/agent_thumbnail.h"
#include "frontend/agent/agent_thumbnail_cache.h"

namespace ce::frontend::webui::thumbnail_api {

inline constexpr std::string_view kPath = "/api/v1/library/thumbnail";

// The box a request may name. A width is clamped by the agent to the widths it stores, and the answer's own size is
// what the page lays out, so a page asking for 300 reads 160 back rather than assuming what it got. The ceiling below
// is the other half of the rule: a number outside it is refused here, because a box that large is a request this build
// does not honour and the agent's own picture bound would clamp it invisibly.
inline constexpr uint32_t kDefaultWidth = agent::kDefaultThumbnailWidth;
inline constexpr uint32_t kMaxBoxEdge = agent::kMaxThumbnailEdge;
// The longest `path` a request may carry: the agent's own per-string bound, which is a Windows path at 3 bytes a code
// unit. A longer one is refused here, so the agent never answers a codec refusal for a request this route could word.
inline constexpr size_t kMaxPathBytes = 32767 * 3;

// The two Content-Types this route answers, and the header names the pane reads its geometry from.
inline constexpr std::string_view kPngContentType = "image/png";
inline constexpr std::string_view kJpegContentType = "image/jpeg";
inline constexpr std::string_view kPngType = "png";
inline constexpr std::string_view kJpegType = "jpeg";
inline constexpr std::string_view kWidthHeader = "X-CE-Width";
inline constexpr std::string_view kHeightHeader = "X-CE-Height";
// Private to this session and stale within a minute: the address names a file, and a file can be re-recorded.
inline constexpr std::string_view kCacheControl = "private, max-age=60";
// The same picture at an address that carries the file's version: it can never stand for another one.
inline constexpr std::string_view kVersionedCacheControl = "private, max-age=86400, immutable";

// The refusal codes the page branches on.
inline constexpr std::string_view kNotFoundCode = "not_found";
inline constexpr std::string_view kInvalidRequestCode = "invalid_request";
inline constexpr std::string_view kAgentUnavailableCode = "agent_unavailable";
inline constexpr std::string_view kAgentNotImplementedCode = "agent_not_implemented";
inline constexpr std::string_view kAgentFailedCode = "agent_failed";
inline constexpr std::string_view kNotReadyCode = "not_ready";

// How often one request asks the agent for a picture that is still being built. The agent waits kThumbnailAnswerWait
// for it each time, so this is about ten seconds.
inline constexpr int kMaxQuestions = 10;

// The ceiling on one picture this route will read and send: the agent's own storage bound, so a file it would not have
// written is one this route would not serve.
inline constexpr uint64_t kMaxPictureBytes = agent::kMaxThumbnailImageBytes;
static_assert(kMaxPictureBytes == 8ull * 1024ull * 1024ull, "the route's picture bound is the agent's own");

}  // namespace ce::frontend::webui::thumbnail_api
