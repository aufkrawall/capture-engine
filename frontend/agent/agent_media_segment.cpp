// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The media_segment body of the desktop-user agent (see agent_media_segment.h for what it owes and why).
#include "frontend/agent/agent_media_segment.h"
#include "frontend/agent/agent_cache_folder.h"
#include "frontend/agent/agent_segment_build.h"

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ce::frontend::agent {
namespace {

// One sweep deletes at most this many expired files, so the first segment after a long pause is not a directory walk
// of everything the cache ever held.
constexpr size_t kMaxSweptFiles = 256;

// An Ok reply's fields and strings, and a refusal's sentence, are the only things this body answers with.
bool HasArguments(const AgentFrame& request, size_t fields, size_t strings) {
    return request.fields.size() >= fields && request.strings.size() >= strings;
}

#if CE_WEBUI_MEDIA_SEGMENT

// The file a request writes, named by the request itself: the same range, index and audio find the same file, so a page
// that asks twice rewrites nothing new and the tray reads what the reply names. The audio selection is part of the name
// because two pieces of one range with different sound are two files: one name would let the second request overwrite
// the piece the first reply named before the tray read it.
std::wstring SegmentFileName(std::string_view canonical, const SegmentBounds& bounds, int64_t selection) {
    uint64_t hash = 1469598103934665603ull;  // FNV-1a, 64-bit
    const auto mix = [&hash](std::string_view text) {
        for (const char byte : text) {
            hash ^= static_cast<unsigned char>(byte);
            hash *= 1099511628211ull;
        }
    };
    mix(canonical);
    const std::string numbers = std::to_string(bounds.start_ms) + "," + std::to_string(bounds.end_ms) + "," +
                                std::to_string(bounds.index) + "," + std::to_string(bounds.count) + "," +
                                std::to_string(selection);
    mix(numbers);
    std::string name;
    name.reserve(20);
    for (int shift = 60; shift >= 0; shift -= 4) {
        const unsigned digit = static_cast<unsigned>((hash >> shift) & 0xF);
        name.push_back(static_cast<char>(digit < 10 ? '0' + digit : 'a' + (digit - 10)));
    }
    return std::wstring(name.begin(), name.end()) + L".m4s";
}

bool WriteSegmentFile(const std::wstring& path, std::string_view bytes) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    size_t written = 0;
    bool ok = true;
    while (written < bytes.size()) {
        DWORD step = 0;
        const DWORD want = static_cast<DWORD>(bytes.size() - written);
        if (WriteFile(file, bytes.data() + written, want, &step, nullptr) == FALSE || step == 0) {
            ok = false;
            break;
        }
        written += step;
    }
    CloseHandle(file);
    if (!ok)
        DeleteFileW(path.c_str());
    return ok;
}

// Deletes the cache files a previous session left behind. The comparison is against the wall clock, because a file's
// last write is an absolute time and the refusal gate's clock is a monotonic count.
void SweepCache(const std::wstring& folder) {
    FILETIME now = {};
    GetSystemTimeAsFileTime(&now);
    ULARGE_INTEGER current = {};
    current.LowPart = now.dwLowDateTime;
    current.HighPart = now.dwHighDateTime;
    constexpr uint64_t kFileTimePerMs = 10000;  // 100 ns ticks
    const uint64_t lifetime = static_cast<uint64_t>(kSegmentCacheLifetimeMs) * kFileTimePerMs;
    WIN32_FIND_DATAW found = {};
    const std::wstring pattern = folder + L"\\*.m4s";
    const HANDLE search = FindFirstFileW(pattern.c_str(), &found);
    if (search == INVALID_HANDLE_VALUE)
        return;
    size_t deleted = 0;
    do {
        if (deleted >= kMaxSweptFiles)
            break;
        if ((found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
            continue;
        ULARGE_INTEGER stamp = {};
        stamp.LowPart = found.ftLastWriteTime.dwLowDateTime;
        stamp.HighPart = found.ftLastWriteTime.dwHighDateTime;
        if (stamp.QuadPart == 0 || current.QuadPart < stamp.QuadPart + lifetime)
            continue;
        const std::wstring path = folder + L"\\" + found.cFileName;
        if (DeleteFileW(path.c_str()) != FALSE)
            ++deleted;
    } while (FindNextFileW(search, &found) != FALSE);
    FindClose(search);
}

#endif  // CE_WEBUI_MEDIA_SEGMENT

}  // namespace

AgentMediaSegment::AgentMediaSegment(AgentMediaSegmentOptions options) : options_(std::move(options)) {}

void AgentMediaSegment::Install(AgentService& service) {
    // One handler, and installing it is what changes this op's answer from the table's "not implemented in this build".
    service.SetHandler(AgentOp::MediaSegment, [this](const AgentFrame& request) { return MediaSegment(request); });
}

int64_t AgentMediaSegment::NowMs() const {
    if (options_.now_ms)
        return options_.now_ms();
    return static_cast<int64_t>(GetTickCount64());
}

void AgentMediaSegment::LogRefusal(const AgentFrame& request, const char* reason, int64_t code) {
    if (!options_.log)
        return;
    const std::string op = AgentOpName(static_cast<uint16_t>(request.op));
    std::string value(reason);
    if (code != 0)
        value += " (" + std::to_string(code) + ")";
    const auto verdict = refusal_gate_.Observe(op + "/" + reason, value, NowMs());
    if (!verdict)
        return;
    options_.log(1, "op " + op + " refused: " + value + ::ce::frontend::SuppressedNote(verdict.suppressed));
}

AgentFrame AgentMediaSegment::Reply(const AgentFrame& request, std::vector<int64_t> fields,
                                    std::vector<std::string> strings) const {
    AgentFrame reply;
    reply.request_id = request.request_id;
    reply.op = request.op;
    reply.status = AgentStatus::Ok;
    reply.fields = std::move(fields);
    reply.strings = std::move(strings);
    return reply;
}

AgentFrame AgentMediaSegment::Refuse(const AgentFrame& request, const AgentPathAnswer& answer) {
    std::string sentence = AgentPathRefusalSentence(answer.refusal);
    if (answer.win32 != 0)
        sentence += " (Win32 " + std::to_string(answer.win32) + ")";
    LogRefusal(request, AgentPathRefusalName(answer.refusal), static_cast<int64_t>(answer.win32));
    return MakeAgentRefusal(HeaderOf(request), AgentStatus::Refused, sentence);
}

AgentFrame AgentMediaSegment::Refuse(const AgentFrame& request, const char* reason, const std::string& sentence,
                                     int64_t code, AgentRefusalCode refusal_code) {
    LogRefusal(request, reason, code);
    return MakeAgentRefusal(HeaderOf(request), AgentStatus::Refused, sentence, refusal_code);
}

const std::wstring& AgentMediaSegment::CacheDir() {
    if (cache_dir_resolved_)
        return cache_dir_;
    cache_dir_resolved_ = true;
    if (!options_.cache_dir.empty()) {
        cache_dir_ = options_.cache_dir;
    } else {
        // The product's own folder, read once: %LOCALAPPDATA% is the person's own per-user tree, which is where a cache
        // that outlives one recording belongs. The name is agent_cache_folder.h's, because the tray proves every segment
        // it reads back lies inside the folder that same function names for it.
        cache_dir_ = DefaultSegmentCacheRoot();
        if (cache_dir_.empty())
            return cache_dir_;
    }
    // The folder and its parents, inwards out: %LOCALAPPDATA%\CaptureEngine may already exist (the thumbnail cache
    // shares it) and the two folders under it are this body's own. Creating them here is what makes the answer "the
    // folder is there" rather than a write failing after the media was already re-muxed.
    std::vector<std::wstring> missing;
    std::wstring step = cache_dir_;
    while (!step.empty()) {
        if (CreateDirectoryW(step.c_str(), nullptr) == FALSE) {
            const DWORD error = GetLastError();
            if (error != ERROR_PATH_NOT_FOUND && error != ERROR_FILE_NOT_FOUND)
                break;                // it exists, or was refused: the attributes below are the answer either way
            missing.push_back(step);  // Windows cannot create a child before its parent
        }
        const size_t slash = step.rfind(L'\\');
        if (slash == std::wstring::npos || slash < 3)
            break;
        step.resize(slash);
    }
    for (auto it = missing.rbegin(); it != missing.rend(); ++it)
        CreateDirectoryW(it->c_str(), nullptr);
    const DWORD attributes = GetFileAttributesW(cache_dir_.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
        cache_dir_.clear();
    return cache_dir_;
}

AgentFrame AgentMediaSegment::MediaSegment(const AgentFrame& request) {
    if (!HasArguments(request, 4, 1))
        return Refuse(request, "shape", "The request did not carry the range, the segment and the path this needs.");
    SegmentBounds bounds;
    bounds.start_ms = request.fields[0];
    bounds.end_ms = request.fields[1];
    bounds.index = request.fields[2];
    bounds.count = request.fields[3];
    // Field 4 is the audio selection, and a four-field request is the audio the file already holds - which is what every
    // caller sent before the field existed.
    const int64_t selection = request.fields.size() > 4 ? request.fields[4] : -1;
    if (selection < -2 || selection >= static_cast<int64_t>(kMaxAudioTracks))
        return Refuse(request, "audio",
                      "The audio is -1 for the recording's own, -2 for a mix of every track, or a track number the probe "
                      "reported.");
    if (bounds.count < 1 || bounds.count > kMaxSegmentCount)
        return Refuse(request, "count",
                      "A range is split into 1 to " + std::to_string(kMaxSegmentCount) + " segments.");
    if (bounds.index < 0 || bounds.index > bounds.count)
        return Refuse(request, "index", "Index 0 is the init segment and 1 to count are the media segments.");
    if (bounds.start_ms < 0 || bounds.end_ms <= bounds.start_ms)
        return Refuse(request, "range", "The range has to end after it starts, in milliseconds.");
    if (bounds.end_ms - bounds.start_ms > bounds.count * kMaxSegmentSpanMs)
        return Refuse(request, "span",
                      "One segment covers at most " + std::to_string(kMaxSegmentSpanMs) +
                          " milliseconds, so split the range into more segments.");
    AgentPathAnswer answer = AdmitExistingPath(options_.roots, request.strings[0], AgentPathKind::File);
    if (!answer.ok())
        return Refuse(request, answer);
    std::string canonical;
    if (!WideToUtf8(answer.canonical, canonical))
        return Refuse(request, "encode", "The recording could not be described to the page.");
#if CE_WEBUI_MEDIA_SEGMENT
    const std::wstring& cache = CacheDir();
    if (cache.empty())
        return Refuse(request, "cache", "The folder media segments are written to could not be found.");
    const uint64_t max_bytes = options_.max_segment_bytes > 0 ? options_.max_segment_bytes : kMaxSegmentBytes;
    const BuiltSegment built = BuildMediaSegment(answer.canonical, bounds, selection, max_bytes);
    switch (built.outcome) {
        case SegmentBuildOutcome::Ok:
            break;
        case SegmentBuildOutcome::OpenFailed:
            return Refuse(request, "open", "That recording's container could not be read.", built.code);
        case SegmentBuildOutcome::NoStreams:
            return Refuse(request, "streams", "That recording carries no picture and no sound this build can read.");
        case SegmentBuildOutcome::SeekFailed:
            return Refuse(request, "seek", "That recording has no index to seek with, so a part of it cannot be sent.",
                          built.code);
        case SegmentBuildOutcome::WriteFailed:
            return Refuse(request, "mux", "The segment could not be built from that recording.", built.code);
        case SegmentBuildOutcome::Empty:
            return Refuse(request, "empty", "The recording ends before that range, so there is nothing to send.");
        case SegmentBuildOutcome::TooLarge:
            return Refuse(request, "too_large",
                          "One segment carries at most " + std::to_string(max_bytes) +
                              " bytes, so split the range into more segments.",
                          0, AgentRefusalCode::SegmentTooLarge);
        case SegmentBuildOutcome::NoAudio:
            return Refuse(request, "no_audio", "That recording holds no audio track, so there is no track to choose.");
        case SegmentBuildOutcome::AudioTrack:
            return Refuse(request, "audio_track",
                          "That recording holds " + std::to_string(built.audio_tracks) +
                              " audio tracks, so that one is not among them.");
        case SegmentBuildOutcome::AudioFailed:
            return Refuse(request, "audio_encode",
                          "That recording's audio could not be turned into something the browser plays.", built.code);
        case SegmentBuildOutcome::AudioMix:
            return Refuse(request, "audio_mix",
                          "That recording's audio tracks are too far apart in time to be mixed into one segment.");
    }
    SweepCache(cache);
    const std::wstring file = cache + L"\\" + SegmentFileName(canonical, bounds, selection);
    if (!WriteSegmentFile(file, built.bytes))
        return Refuse(request, "write", "The segment could not be written to the cache.");
    std::string file_utf8;
    if (!WideToUtf8(file, file_utf8))
        return Refuse(request, "encode", "The segment's own path could not be described to the page.");
    return Reply(request, {static_cast<int64_t>(built.bytes.size()), built.sealed ? 1 : 0},
                 {std::move(canonical), std::move(file_utf8)});
#else
    (void)canonical;
    // The path was admitted, so the answer is about this build and not about the file: the page falls back to opening
    // the recording in the person's own player.
    return MakeAgentRefusal(HeaderOf(request), AgentStatus::NotImplementedInThisBuild,
                            "This build has no media segmenter, so open the recording in your own video player.");
#endif
}

}  // namespace ce::frontend::agent
