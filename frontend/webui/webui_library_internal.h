// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// What the two halves of the Library page's routes share (webui_library_routes.cpp's listing, probe and picture read,
// and webui_library_actions.cpp's four mutations): the folder words, the name rules, the capture time the runtime
// writes into every name it publishes, and the one answer each agent status becomes. The thumbnail and media routes
// take one rule from here as well: which file the runtime may still be writing (IsCaptureBeingWritten).
//
// These are the rules that decide what a request may name, so they live in one place: a mutation joins a path only from
// a name that passed all of them, and the listing leaves out a record whose name it could not hand back to one. Nothing
// outside frontend/webui includes this header, and none of it is part of the wire contract - webui_library_api.h is.

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "frontend/agent/agent_protocol.h"
#include "frontend/webui/webui_http.h"
#include "frontend/webui/webui_library_api.h"
#include "frontend/webui/webui_router.h"
#include "frontend/webui/webui_runtime_facade.h"

namespace ce::frontend::webui::library_detail {

using library_api::FolderKind;

// The first value of the query parameter `name`, or nullptr. ParseQuery keeps one pair per name and drops what it
// cannot decode, so this cannot see two answers for one question.
inline const std::string* FindParameter(const std::vector<std::pair<std::string, std::string>>& pairs,
                                        std::string_view name) {
    for (const auto& pair : pairs) {
        if (pair.first == name)
            return &pair.second;
    }
    return nullptr;
}

// The folder's own name, for the page's sentence: a listing answer never carries a folder a mutation would accept.
inline std::string LeafOf(std::string_view folder) {
    const size_t cut = folder.find_last_of("\\/");
    const std::string_view leaf = cut == std::string_view::npos ? folder : folder.substr(cut + 1);
    return std::string(leaf);
}

// One file of that folder: the settings' spelling plus one validated name. The result is UTF-8 text, not a resolved
// path - the agent decodes it as the person's own folder layout and admits it again.
inline std::string JoinFolder(std::string_view folder, std::string_view name) {
    std::string path(folder);
    if (!path.empty() && path.back() != '\\' && path.back() != '/')
        path.push_back('\\');
    path.append(name);
    return path;
}

// "recordings" | "replays" | "screenshots", exactly. False for anything else, including a word in another case: a
// request names a folder this build knows, not a spelling of one.
inline bool FolderKindFromWord(std::string_view word, FolderKind& out) {
    if (word == library_api::kRecordings) {
        out = FolderKind::Recordings;
        return true;
    }
    if (word == library_api::kReplays) {
        out = FolderKind::Replays;
        return true;
    }
    if (word == library_api::kScreenshots) {
        out = FolderKind::Screenshots;
        return true;
    }
    return false;
}

inline std::string_view WordOf(FolderKind kind) {
    switch (kind) {
        case FolderKind::Recordings:
            return library_api::kRecordings;
        case FolderKind::Replays:
            return library_api::kReplays;
        case FolderKind::Screenshots:
            return library_api::kScreenshots;
    }
    return library_api::kRecordings;
}

// The settings folder a kind resolves to, or nullptr when the settings leave it empty.
inline const std::string* FolderOf(const SettingsPaths& paths, FolderKind kind) {
    switch (kind) {
        case FolderKind::Recordings:
            return paths.output_dir.empty() ? nullptr : &paths.output_dir;
        case FolderKind::Replays:
            return paths.replay_dir.empty() ? nullptr : &paths.replay_dir;
        case FolderKind::Screenshots:
            return paths.screenshot_dir.empty() ? nullptr : &paths.screenshot_dir;
    }
    return nullptr;
}

// The sentence for "the settings name no such folder", which is the route's own and carries no path.
inline const char* FolderMissingSentence(FolderKind kind) {
    switch (kind) {
        case FolderKind::Recordings:
            return "Capture Engine does not know where your recordings are.";
        case FolderKind::Replays:
            return "Capture Engine does not know where your replays are.";
        case FolderKind::Screenshots:
            return "Capture Engine does not know where your screenshots are.";
    }
    return "Capture Engine does not know where your media is.";
}

// Case-insensitive suffix test over ASCII, so `.MP4` and `.mp4` are the same extension.
inline bool HasSuffix(std::string_view text, std::string_view suffix) {
    if (suffix.size() > text.size())
        return false;
    const std::string_view tail = text.substr(text.size() - suffix.size());
    for (size_t index = 0; index < tail.size(); ++index) {
        char character = tail[index];
        if (character >= 'A' && character <= 'Z')
            character = static_cast<char>(character - 'A' + 'a');
        if (character != suffix[index])
            return false;
    }
    return true;
}

// The lower-case extension of a name or a path, with its dot, or "" when it has none.
inline std::string LowerExtension(std::string_view text) {
    const size_t dot = text.find_last_of('.');
    if (dot == std::string_view::npos)
        return std::string();
    std::string extension;
    extension.reserve(text.size() - dot);
    for (size_t index = dot; index < text.size(); ++index) {
        char character = text[index];
        if (character >= 'A' && character <= 'Z')
            character = static_cast<char>(character - 'A' + 'a');
        extension.push_back(character);
    }
    return extension;
}

// A recording, a replay and a screenshot: the containers the runtime writes (mp4, mov, mkv) and the pictures a capture
// publishes (png, avif, jpg, jpeg). A file with another extension is one the Library page does not list.
inline bool IsVideoName(std::string_view name) {
    for (const std::string_view suffix : library_api::kVideoSuffixes) {
        if (HasSuffix(name, suffix))
            return true;
    }
    return false;
}

inline bool IsImageName(std::string_view name) {
    for (const std::string_view suffix : library_api::kImageSuffixes) {
        if (HasSuffix(name, suffix))
            return true;
    }
    return false;
}

// The picture type of a name this route serves, or nullptr. The type comes from the extension and never from a reply's
// claim: an address that hands out bytes says what they are from what it validated.
inline const char* PictureContentType(std::string_view name) {
    const std::string extension = LowerExtension(name);
    if (extension == ".png")
        return library_api::kPngContentType.data();
    if (extension == ".jpg" || extension == ".jpeg")
        return library_api::kJpegContentType.data();
    if (extension == ".avif")
        return library_api::kAvifContentType.data();
    return nullptr;
}

// A name one folder can hold, as the mutations accept it: not empty, inside kMaxNameBytes, no separator of either kind,
// not "." or "..", no trailing dot or space (the spellings Windows rewrites before it resolves them), none of the
// characters a file name cannot carry, and an extension that is one of the two sets above. A rename adds one rule of
// its own, checked by the caller: the new name keeps the old one's extension, because the bytes do not change and a
// picture renamed `.mp4` would be a lie.
inline bool IsPlainMediaName(std::string_view name) {
    if (name.empty() || name.size() > library_api::kMaxNameBytes)
        return false;
    if (name == "." || name == "..")
        return false;
    if (name.find('\\') != std::string_view::npos || name.find('/') != std::string_view::npos)
        return false;
    if (name.back() == '.' || name.back() == ' ')
        return false;
    for (const char character : name) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte < 0x20 || character == ':' || character == '*' || character == '?' || character == '"' ||
            character == '<' || character == '>' || character == '|') {
            return false;
        }
    }
    return IsVideoName(name) || IsImageName(name);
}

// The name without its extension, for the HDR pair: one capture publishes its AVIF and its PNG under one name seed.
inline std::string StemOf(std::string_view name) {
    const size_t dot = name.find_last_of('.');
    if (dot == std::string_view::npos)
        return std::string(name);
    return std::string(name.substr(0, dot));
}

namespace detail {

inline bool AllDigits(std::string_view text) {
    if (text.empty())
        return false;
    for (const char character : text) {
        if (character < '0' || character > '9')
            return false;
    }
    return true;
}

inline int Number(std::string_view text) {
    int value = 0;
    for (const char character : text)
        value = value * 10 + (character - '0');
    return value;
}

// The index of the '_' that starts a capture seed, and the time it holds. The shape is
// `_YYYYMMDDTHHMMSSmmmZ_p<pid>_s<seq>[_c<attempt>].<ext>` (common/capture/reserved_capture_output.cpp), scanned for
// because the prefix in front of it is a profile's own name and may hold anything a file name can.
inline bool FindSeed(std::string_view name, size_t& offset, int64_t& unix_ms) {
    constexpr size_t kStampBytes = 19;  // YYYYMMDD T HHMMSSmmm
    for (size_t start = 0; start + 1 < name.size(); ++start) {
        if (name[start] != '_')
            continue;
        const std::string_view rest = name.substr(start + 1);
        if (rest.size() < kStampBytes + 4)
            continue;
        if (!AllDigits(rest.substr(0, 8)) || rest[8] != 'T')
            continue;
        if (!AllDigits(rest.substr(9, 9)) || rest[18] != 'Z')
            continue;
        // `_p` is two bytes (reserved_capture_output.cpp writes `...Z_p%lu_s%llu`), so the pid starts right after it.
        if (rest.substr(19, 2) != "_p")
            continue;
        std::string_view after = rest.substr(21);
        size_t end = after.find('_');
        if (end == std::string_view::npos || !AllDigits(after.substr(0, end)))
            continue;
        after = after.substr(end);
        if (after.substr(0, 2) != "_s")
            continue;
        after = after.substr(2);
        end = after.find_first_of("_.");
        if (end == std::string_view::npos || !AllDigits(after.substr(0, end)))
            continue;
        after = after.substr(end);
        if (after.compare(0, 2, "_c") == 0) {
            after = after.substr(2);
            end = after.find('.');
            if (end == std::string_view::npos || !AllDigits(after.substr(0, end)))
                continue;
            after = after.substr(end);
        }
        if (after.size() < 2 || after[0] != '.')
            continue;
        const std::string_view extension = after.substr(1);
        if (extension.size() > 16)
            continue;
        bool plain = true;
        for (const char character : extension) {
            const auto byte = static_cast<unsigned char>(character);
            const bool letter = (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z');
            if (!letter && (byte < '0' || byte > '9'))
                plain = false;
        }
        if (!plain)
            continue;
        // The stamp is UTC to the millisecond. The kernel is what decides whether it names a real instant: a February
        // 30th, a month 13 or a leap second are refused by the round trip below.
        SYSTEMTIME utc = {};
        utc.wYear = static_cast<WORD>(Number(rest.substr(0, 4)));
        utc.wMonth = static_cast<WORD>(Number(rest.substr(4, 2)));
        utc.wDay = static_cast<WORD>(Number(rest.substr(6, 2)));
        utc.wHour = static_cast<WORD>(Number(rest.substr(9, 2)));
        utc.wMinute = static_cast<WORD>(Number(rest.substr(11, 2)));
        utc.wSecond = static_cast<WORD>(Number(rest.substr(13, 2)));
        utc.wMilliseconds = static_cast<WORD>(Number(rest.substr(15, 3)));
        FILETIME file_time = {};
        if (SystemTimeToFileTime(&utc, &file_time) == FALSE)
            continue;
        SYSTEMTIME back = {};
        if (FileTimeToSystemTime(&file_time, &back) == FALSE)
            continue;
        if (back.wYear != utc.wYear || back.wMonth != utc.wMonth || back.wDay != utc.wDay || back.wHour != utc.wHour ||
            back.wMinute != utc.wMinute || back.wSecond != utc.wSecond || back.wMilliseconds != utc.wMilliseconds) {
            continue;
        }
        ULARGE_INTEGER ticks = {};
        ticks.LowPart = file_time.dwLowDateTime;
        ticks.HighPart = file_time.dwHighDateTime;
        // 1601-01-01 to 1970-01-01 in 100 ns ticks, which is what a FILETIME counts.
        constexpr int64_t kEpochTicks = 116444736000000000ll;
        const int64_t hundred_ns = static_cast<int64_t>(ticks.QuadPart) - kEpochTicks;
        if (hundred_ns < 0)
            continue;
        offset = start;
        unix_ms = hundred_ns / 10000;
        return true;
    }
    return false;
}

}  // namespace detail

// The capture time the runtime writes into every name (common/capture/reserved_capture_output.cpp), in Unix
// milliseconds: true when the name carries that shape. A name that does not (a file renamed by hand, a file copied in
// from elsewhere) answers false, which is why the listing sends a time only when it can read one instead of guessing
// from a write order it does not have.
inline bool ParseCaptureTime(std::string_view name, int64_t& unix_ms) {
    size_t offset = 0;
    return detail::FindSeed(name, offset, unix_ms);
}

// True when the name is a replay: the runtime writes one with the `_replay` suffix of the profile's name
// (RecordingOutputPrefix), which is the only thing that tells a replay from a recording when both folders are the same.
inline bool IsReplayName(std::string_view name) {
    size_t offset = 0;
    int64_t unix_ms = 0;
    if (!detail::FindSeed(name, offset, unix_ms))
        return false;
    return HasSuffix(name.substr(0, offset), "_replay");
}

// True when the name is one the runtime writes a recording or a replay under before it publishes it
// (library_api::kStagingPrefixes): the whole prefix in front of the seed, exactly, so a profile's own name that merely
// ends the same way is not one.
inline bool IsStagingName(std::string_view name) {
    size_t offset = 0;
    int64_t unix_ms = 0;
    if (!detail::FindSeed(name, offset, unix_ms))
        return false;
    const std::string_view prefix = name.substr(0, offset);
    for (const std::string_view staging : library_api::kStagingPrefixes) {
        if (prefix == staging)
            return true;
    }
    return false;
}

// True while the runtime may be writing a staging file: a recording starting, live or stopping, or one still being
// finalized. A runtime that answers no status counts as writing, because the cost of a wrong "no" is a picture of a file
// that is still growing, and of a wrong "yes" only a tile that waits for the next listing.
inline bool RuntimeMayBeWritingCaptures(RuntimeFacade& runtime) {
    StatusSnapshot status;
    if (!runtime.GetStatus(status))
        return true;
    return status.recording.state != RecordingState::Idle || status.finalizing_count > 0;
}

// The one rule the listing, the probe, the thumbnail and the two media routes share: the file at `path` (a path or a
// bare name) is a capture the runtime may still be writing, so nothing opens it to picture, probe or play it.
inline bool IsCaptureBeingWritten(RuntimeFacade& runtime, std::string_view path) {
    return IsStagingName(LeafOf(path)) && RuntimeMayBeWritingCaptures(runtime);
}

// The answer a read route gives a file IsCaptureBeingWritten names, and one diagnostic line per refusal. The listing
// marks such a file, so a page asks for it only from a listing read just before the recording started: the lines are
// bounded by what a person does, not by a timer.
using RouteLogSink = std::function<void(int32_t, const std::string&)>;
inline void WriteInProgress(HttpResponse& out, const RouteLogSink& log, std::string_view route,
                            std::string_view path) {
    WebUiRouter::WriteError(out, 409, library_api::kInProgressCode, std::string(library_api::kInProgressSentence));
    if (log)
        log(0, "[WebUI.Library] in_progress refused route=" + std::string(route) + " name=" + LeafOf(path).substr(0, 96));
}

// What one agent reply means for a route of this page, and the answer it writes when the reply is not Ok: "no agent" is
// a 503 in the seam's own sentence, "not implemented in this build" a 501 in the op's, the agent's own failure a 502,
// and the agent's refusal the status and code the caller names - because the same refusal is a 404 about a file and a
// 409 about an action. True means the reply is Ok and the caller reads it; false means `out` already holds the answer.
//
// `refused_sentence` is used only when a refusal carried no words at all: every refusal this page can meet names its
// rule and never the path it was about, which is why the agent's sentence is repeated as it is.
inline bool Answered(const agent::AgentFrame& reply, int refused_status, std::string_view refused_code,
                     std::string_view refused_sentence, HttpResponse& out) {
    const std::string sentence = reply.strings.empty() ? std::string() : reply.strings.front();
    switch (reply.status) {
        case agent::AgentStatus::Ok:
            return true;
        case agent::AgentStatus::Unavailable:
            WebUiRouter::WriteError(out, 503, library_api::kNoAgentCode,
                                    sentence.empty() ? "The desktop-user agent is not running." : sentence);
            return false;
        case agent::AgentStatus::NotImplementedInThisBuild:
            WebUiRouter::WriteError(out, 501, library_api::kNotImplementedCode,
                                    sentence.empty() ? "This build cannot do that." : sentence);
            return false;
        case agent::AgentStatus::Refused:
            WebUiRouter::WriteError(out, refused_status, refused_code,
                                    sentence.empty() ? std::string(refused_sentence) : sentence);
            return false;
        case agent::AgentStatus::Internal:
            WebUiRouter::WriteError(out, 502, library_api::kAgentFailedCode,
                                    sentence.empty() ? "The desktop-user agent could not finish that." : sentence);
            return false;
    }
    // A status outside the five this build knows is two builds disagreeing, not an answer a person can act on, so it
    // says so instead of borrowing another answer's words.
    WebUiRouter::WriteError(out, 502, library_api::kAgentFailedCode,
                            "The desktop-user agent answered a status this build does not know.");
    return false;
}

}  // namespace ce::frontend::webui::library_detail
