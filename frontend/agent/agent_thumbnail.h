// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The thumbnail body of the desktop-user agent (llm-wiki/webui.md, plan slice 2 item 4).
//
// One row of the protocol table, and the picture a Library tile shows: the shell's own thumbnail first, the file's
// nearest keyframe when the shell has none, and one of them cached so that a grid of two hundred recordings is read
// once. The request carries the box the page wants and the last write time its listing knows; the reply carries the
// picture's own size, its size on disk, the path it was written to and which of the two encodings it is.
//
// The path is admitted exactly as the six file operations and the media probe admit theirs (agent_paths.h): resolved as
// the desktop user, refused when it is a link or outside the roots, and a folder is refused as a folder. This body adds
// no path rule of its own.
//
// The box: the page asks with a width and a height, and the width is clamped to the sizes the page uses - 96, 160,
// 320 and 960 for tiles, 1920, 2560 and 3840 for a recording that was opened - the nearest of them that does not
// exceed the request. A width under 96 is answered at 96 rather than refused, because a page asking for a smaller tile is asking for a smaller rendering of the same picture, and the
// set is what keeps one file per tile from becoming one file per pixel. A height of 0 or less means a square box the
// width's own size, and a height above twice the width is clamped to it: the widest thing that fits is a poster, and
// the bound is what keeps a page from asking for a 96x4096 picture per file. The picture itself then fits inside the
// box with its own aspect, which is why the reply carries the size it actually has - a 16:9 frame in a square box
// answers 320x180, never 320x320.
//
// The third field is the last write time the page's listing carries. It cannot make an answer stale - the cache key is
// the file's own identity, size and time, read from the handle that was admitted - so this body only compares them: a
// page working from a listing older than the file says so in one gated log line, and the picture is built for the file
// as it is now. A difference is therefore a symptom worth seeing and never an argument to serve something older.
//
// The cache is agent_thumbnail_cache.h's: the person's own `%LOCALAPPDATA%\CaptureEngine\webui_cache\thumbs`, keyed by
// (volume, file index, size, write time, box), capped at 256 MiB by removing the least recently used picture. Three
// properties matter to a page and each is a rule:
//   - a hit answers without the shell and without the decoder, so a redraw of the grid costs one frame per tile;
//   - a cached file that has been deleted is rebuilt, never refused: the cache is derived data and the answer is the
//     picture, whether or not an earlier one survived;
//   - a cache folder that cannot be created is a refusal this body words, with AgentStatus::Internal, because nothing
//   is
//     wrong with the request and everything is wrong with this process's own folder.
//
// The reply's strings are the picture's path and its type (`png` or `jpeg`). The path is inside the cache and never the
// recording's: the tray reads the picture by that path, so what it reads is a file this process wrote, and the route
// that serves it checks it is under the tray's own cache folder before it opens anything.
//
// A refusal is one renderable sentence. The reasons are:
//   - shape: the request carried fewer than three fields or no path;
//   - size: a negative width or a box whose height cannot be honoured;
//   - too_large: the file is larger than kMaxProbeBytes, the same bound the media probe refuses on and for the same
//     reason - a path naming something no recorder wrote is refused before a demuxer meets it;
//   - scale: the picture could not be brought down to the box (AgentStatus::Internal);
//   - no_picture: the shell has no thumbnail and the file has no frame this build decodes. Both reasons are logged, so
//   a
//     report says whether the shell answered nothing or a codec was missing;
//   - still_working: the picture is not ready yet (AgentRefusalCode::StillWorking). It is being built on its own thread
//     (agent_thumbnail_build.h) and the same request asks for it again;
//   - not_started: every build slot was taken all the while (AgentRefusalCode::NotStarted). Nothing was begun, so a
//     request to look at the file again has to say so again;
//   - cache: the cache folder could not be named, created or read (AgentStatus::Internal);
//   - encode: the picture could not be written, or the path to it could not be described to the page
//     (AgentStatus::Internal).
// Every other value is the path admission's own (agent_paths.h), answered with AgentStatus::Refused.

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "frontend/agent/agent_paths.h"
#include "frontend/agent/agent_probe_media.h"
#include "frontend/agent/agent_protocol.h"
#include "frontend/agent/agent_server.h"
#include "frontend/agent/agent_thumbnail_build.h"
#include "frontend/agent/agent_thumbnail_cache.h"
#include "frontend/agent/agent_thumbnail_image.h"
#include "frontend/app/log_change_gate.h"

namespace ce::frontend::agent {

// The widths a picture is stored at, ascending: tiles up to 960, and from 1920 on what an opened recording shows on the
// whole screen. The page asks for one and this is the set the cache is keyed by, so it bounds the files per recording.
constexpr uint32_t kThumbnailWidths[] = {96, 160, 320, 960, 1920, 2560, 3840};
constexpr size_t kThumbnailWidthCount = sizeof(kThumbnailWidths) / sizeof(kThumbnailWidths[0]);
// What a request that asks for no width gets: the tile a Library grid draws.
constexpr uint32_t kDefaultThumbnailWidth = 320;
// Most pictures are built well inside this. It is short because the agent answers nothing else meanwhile.
constexpr std::chrono::milliseconds kThumbnailAnswerWait{1000};

// The producers, the cache and the log, injected. A default-constructed struct has no roots, no producers and no log,
// which is the state a test starts from; AgentThumbnailDefaults() fills in the product's own three.
struct AgentThumbnailOptions {
    AgentRoots roots;
    // Empty selects DefaultThumbnailCacheRoot().
    std::wstring cache_root;
    uint64_t cache_bytes = kThumbnailCacheBytes;
    ThumbnailProducer shell;
    ThumbnailProducer decode;
    ThumbnailEncoder encode;
    // How long one request waits for its picture (agent_thumbnail_build.h).
    std::chrono::milliseconds answer_wait = kThumbnailAnswerWait;
    // One complete line per call, the agent's own sink (0 info, 1 warning, 2 error).
    std::function<void(int32_t, const std::string&)> log;
    // The refusal gate's clock; empty selects GetTickCount64.
    std::function<int64_t()> now_ms;
};

// The product's shell, keyframe decode and encoder, with `roots` copied in and no log.
AgentThumbnailOptions AgentThumbnailDefaults(AgentRoots roots);

// The body. One object per agent session: it owns the cache and nothing else outlives a request.
class AgentThumbnail {
public:
    explicit AgentThumbnail(AgentThumbnailOptions options);
    AgentThumbnail(const AgentThumbnail&) = delete;
    AgentThumbnail& operator=(const AgentThumbnail&) = delete;

    // Installs the body into `service`. This object must outlive that use.
    void Install(AgentService& service);

    AgentFrame Thumbnail(const AgentFrame& request);

private:
    // An Ok reply for `request` with these fields and strings.
    AgentFrame Reply(const AgentFrame& request, std::vector<int64_t> fields, std::vector<std::string> strings) const;
    // A refusal of `request` carrying the sentence for `answer`, with the Win32 code appended when there is one.
    AgentFrame Refuse(const AgentFrame& request, const AgentPathAnswer& answer);
    // A refusal of `request` with `status` and `sentence`, for a reason that is not a path rule.
    AgentFrame Refuse(const AgentFrame& request, AgentStatus status, const char* reason, std::string_view sentence);
    // One gated line per refusal, folded per op and reason so a page asking in a loop cannot flood the log.
    void LogRefusal(const AgentFrame& request, const char* reason, int code, bool from_win32 = false);
    // Records what one finished build left: a picture in the cache, or a file without one. Every build ends here, also
    // the one whose request was answered before it was done.
    void Settle(const ThumbnailBuild& build);
    int64_t NowMs() const;
    // The box a request asks for: the width clamped to kThumbnailWidths and the height derived or clamped. False when
    // the request names a size no tile has, which is a value outside what a width can be.
    bool BoxOf(int64_t requested_width, int64_t requested_height, uint32_t& width, uint32_t& height) const;
    // The cache key of `answer`: the file's own identity, size and time, and the box.
    static bool KeyOf(const AgentPathAnswer& answer, uint32_t box_width, uint32_t box_height, ThumbnailKey& key);
    // The size of the picture a cache hit names, read from its own header. False when the file is gone, empty or not a
    // picture, and the body then builds one instead of refusing.
    static bool CachedSize(const std::wstring& path, uint32_t& width, uint32_t& height);

    AgentThumbnailOptions options_;
    ThumbnailCache cache_;
    ThumbnailBuilder builder_;
    // Set once the folder exists, so a working cache costs one flag read per request and a broken one is reported again
    // rather than remembered as broken for the session.
    bool cache_ready_ = false;
    // A refused op is worth one line per reason and minute; a page that retries a refusal is not an event.
    ::ce::frontend::ChangeGate refusal_gate_{60000};
    // The page-time disagreement is the same kind of line, at its own name so it cannot hide a refusal.
    ::ce::frontend::ChangeGate stale_gate_{60000};
};

}  // namespace ce::frontend::agent
