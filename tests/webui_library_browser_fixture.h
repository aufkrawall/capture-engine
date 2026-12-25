// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The Library page's browser fixture: the three folders the settings name, the media files inside them, and the answers
// every op the page asks for needs.
//
// It is a header rather than part of tests/test_webui_fixture_server.cpp because the fixture server already carries the
// Games page's scripted answers and this page's add a folder tree, a picture and a probe. One agent answers every op of
// one session, so the folder listing installed here serves the Benchmarks fixture's folder as well: the Benchmarks
// fixture writes its reports and this one answers them, without either page losing its step.
//
// What the fixture publishes:
//   - Videos\capture_20261207T101010123Z_p4242_s0.mkv          a recording (Matroska: the MSE path)
//   - Replays\Scripted_replay_20261207T101010124Z_p4242_s0.mkv  a replay, in its own folder
//   - Pictures\screenshot_20261207T112233456Z_p4242_s0.png     a 2x2 picture the browser really renders
//   - Pictures\screenshot_20261207T112233456Z_p4242_s0.avif    the HDR variant of that same capture (same bytes: the
//                                                              page's step reads the pair, not the AVIF codec)
//   - the `thumbnail` op refuses, which is what a shell that cannot picture a Matroska file answers, so the page's
//     placeholder is exercised instead of a broken image
//   - `media_segment` answers "not implemented in this build", which is the plan's own case for a tree built without
//   the
//     segmenter: the page must offer the file to the person's own player instead of a dead window
#pragma once

#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "frontend/agent/agent_link.h"
#include "frontend/agent/agent_media_segment.h"
#include "frontend/agent/agent_paths.h"
#include "frontend/agent/agent_probe_media.h"
#include "frontend/agent/agent_protocol.h"
#include "tests/webui_library_real_media.h"

// Not the namespace of webui_library_fixture.h: both name their files kRecording and kReplay, with other values, and the
// linker keeps one of two inline variables of the same name.
namespace ce::test_webui_library_browser {

using ce::frontend::agent::AgentFrame;
using ce::frontend::agent::AgentOp;
using ce::frontend::agent::AgentStatus;
using ce::frontend::agent::FakeAgent;
using ce::frontend::agent::HeaderOf;
using ce::frontend::agent::MakeAgentRefusal;

// The names the fixture publishes, and the words the page's step asserts.
inline constexpr const char* kRecording = "capture_20261207T101010123Z_p4242_s0.mkv";
inline constexpr const char* kReplay = "Scripted_replay_20261207T101010124Z_p4242_s0.mkv";
inline constexpr const char* kScreenshot = "screenshot_20261207T112233456Z_p4242_s0.png";
inline constexpr const char* kScreenshotHdr = "screenshot_20261207T112233456Z_p4242_s0.avif";

// A 2 x 2 opaque PNG, 74 bytes: written out here so the fixture needs no encoder for the one picture a browser step
// decodes. Its four pixels are the same warm colour, which is why the step can assert a natural size and not a colour.
inline const char* kPictureHex =
    "89504e470d0a1a0a0000000d494844520000000200000002080600000072b60d24000000114944415478da6338a121f21f8419600c00475c0"
    "80d63e3279a0000000049454e44ae426082";

// What the page's four actions carried, so a browser step can tell a press that reached the agent from one that did
// not.
struct Actions {
    std::mutex mutex;
    std::vector<std::string> reveals;
    std::vector<std::string> recycles;
    std::vector<std::string> renames;
    // The `open_external` requests, in order: "Open in your player", which is a different op from reveal's and therefore
    // counted apart from it.
    std::vector<std::string> opens;
    // The audio selection of every media_segment request, in order: what the lightbox's switcher asked for, which is the
    // one thing a page cannot show a browser step on its own. A request that carried no field is "-", the op's default.
    std::vector<std::string> segments;

    // "<reveals> <recycles> <renames> <segments> <last audio selection> <opens>": the presses, then what the player asked
    // the segment route for - the count first, so a step can wait for a new request rather than for a sentence - and last
    // the opens, appended so that a step reading the earlier positions keeps reading them.
    std::string Report() {
        std::lock_guard<std::mutex> lock(mutex);
        return std::to_string(reveals.size()) + " " + std::to_string(recycles.size()) + " " +
               std::to_string(renames.size()) + " " + std::to_string(segments.size()) + " " +
               (segments.empty() ? std::string("-") : segments.back()) + " " + std::to_string(opens.size());
    }
};

// The folders the settings point at, as UTF-8 text.
struct Folders {
    std::string videos;
    std::string replays;
    std::string pictures;
};

inline std::string DecodeHex(const char* hex) {
    std::string bytes;
    const std::string text(hex);
    for (size_t index = 0; index + 1 < text.size(); index += 2) {
        const auto high = static_cast<unsigned char>(text[index]);
        const auto low = static_cast<unsigned char>(text[index + 1]);
        const auto digit = [](unsigned char value) -> int {
            if (value >= '0' && value <= '9')
                return value - '0';
            if (value >= 'a' && value <= 'f')
                return value - 'a' + 10;
            return -1;
        };
        const int top = digit(high);
        const int bottom = digit(low);
        if (top < 0 || bottom < 0)
            return bytes;
        bytes.push_back(static_cast<char>(top * 16 + bottom));
    }
    return bytes;
}

inline std::filesystem::path FixtureRoot() {
    return std::filesystem::temp_directory_path() /
           ("ce_webui_fixture_library." + std::to_string(GetCurrentProcessId()));
}

inline std::filesystem::path SegmentCacheRoot() {
    return FixtureRoot() / "cache";
}

inline bool EndsWithName(const std::string& path, const char* leaf) {
    const std::string suffix(leaf);
    return path.size() >= suffix.size() && path.compare(path.size() - suffix.size(), suffix.size(), suffix) == 0;
}

inline void WriteFile(const std::filesystem::path& path, const std::string& bytes) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

inline std::string Utf8(const std::filesystem::path& path) {
    std::string text;
    if (!ce::frontend::agent::WideToUtf8(path.wstring(), text))
        return std::string();
    return text;
}

// The lower-case extension of a path, with its dot: the type an open answers is decided by the extension here, as the
// product decides it by the demuxer it would use.
inline std::string LowerExtension(const std::string& path) {
    const size_t dot = path.find_last_of('.');
    if (dot == std::string::npos)
        return std::string();
    std::string extension;
    for (size_t index = dot; index < path.size(); ++index) {
        char character = path[index];
        if (character >= 'A' && character <= 'Z')
            character = static_cast<char>(character - 'A' + 'a');
        extension.push_back(character);
    }
    return extension;
}

inline std::string Record(const std::string& name, uint64_t size) {
    ce::frontend::agent::AgentListEntry entry;
    entry.name = name;
    entry.size = size;
    entry.file = true;
    return ce::frontend::agent::FormatListEntryRecord(entry);
}

// The picture's own bytes, read back from the file the fixture wrote: the image route serves the file, and a step that
// asserted anything but the file would not be testing the route.
inline uint64_t SizeOf(const std::filesystem::path& path) {
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    return error ? 0 : static_cast<uint64_t>(size);
}

// The replay the real probe and the real segmenter answer for. CE_WEBUI_FIXTURE_REPLAY=<path> names a recording of this
// PC instead of the synthetic one, read where it lies: the way to see whether this browser plays what a real capture
// holds (a 3840x2160 10-bit full-range AV1 file at 120 fps, say), without a codec the test binary would have to carry.
inline std::filesystem::path ReplayPath() {
    static const std::filesystem::path path = [] {
        wchar_t named[1024] = {};
        const DWORD length = GetEnvironmentVariableW(L"CE_WEBUI_FIXTURE_REPLAY", named, 1024);
        return length > 0 && length < 1024 ? std::filesystem::path(named) : FixtureRoot() / "Replays" / kReplay;
    }();
    return path;
}

inline bool IsReplay(const std::string& path) {
    return EndsWithName(path, Utf8(ReplayPath().filename()).c_str());
}

// Writes the fixture's media, scripts every op the Library page asks for, and answers the two folders it needs back.
// `benchmark_folder` is the Benchmarks fixture's own folder: its listing is answered here so the two pages share one
// agent without either losing its answers.
inline Folders PrepareFixture(FakeAgent& agent, const std::string& benchmark_folder) {
    const std::filesystem::path root = FixtureRoot();
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
    for (const char* name : {"Videos", "Replays", "Pictures"})
        std::filesystem::create_directories(root / name, ignored);
    const std::string picture = DecodeHex(kPictureHex);
    WriteFile(root / "Videos" / kRecording, std::string(4096, '\x01'));
    // A real, decodable 12 s 160x96 H.264 + 2-track PCM Matroska recording so the browser suite drives the real
    // AgentProbeMedia and AgentMediaSegment pipeline into Chromium's MediaSource decoder.
    (void)WriteRealReplayMkv(root / "Replays" / kReplay);
    WriteFile(root / "Pictures" / kScreenshot, picture);
    WriteFile(root / "Pictures" / kScreenshotHdr, picture);

    Folders folders;
    folders.videos = Utf8(root / "Videos");
    folders.replays = Utf8(ReplayPath().parent_path());
    folders.pictures = Utf8(root / "Pictures");
    const uint64_t recording_size = SizeOf(root / "Videos" / kRecording);
    const uint64_t replay_size = SizeOf(ReplayPath());
    const uint64_t picture_size = SizeOf(root / "Pictures" / kScreenshot);

    agent.Answer(AgentOp::ListFolder, [folders, benchmark_folder, recording_size, replay_size,
                                       picture_size](const AgentFrame& request) {
        AgentFrame reply;
        reply.status = AgentStatus::Ok;
        const int64_t cursor = request.fields.empty() ? 0 : request.fields[0];
        const std::string folder = request.strings.empty() ? std::string() : request.strings.front();
        if (folder == folders.videos) {
            reply.fields = {0, 1, 0};
            reply.strings = {folder, Record(kRecording, recording_size)};
        } else if (folder == folders.replays) {
            reply.fields = {0, 1, 0};
            reply.strings = {folder, Record(Utf8(ReplayPath().filename()), replay_size)};
        } else if (folder == folders.pictures) {
            reply.fields = {0, 2, 0};
            reply.strings = {folder, Record(kScreenshot, picture_size), Record(kScreenshotHdr, picture_size)};
        } else if (folder == benchmark_folder && cursor == 0) {
            // The Benchmarks fixture's own folder: its three files, in the order its page expects them.
            reply.fields = {0, 3, 0};
            reply.strings = {folder, Record("Benchmark_A_2026-12-01_10-00-00.html", 4096), Record("notes.txt", 12),
                             Record("Benchmark_B_2026-12-02_11-00-00.html", 4096)};
        } else {
            // One page each, and a cursor past it ends the listing, which is how the agent answers a short folder.
            reply.fields = {0, 0, 0};
            reply.strings = {folder};
        }
        return reply;
    });
    // The one op that hands a file over: opened as this process may, with the type its own extension names. The report
    // route and the two Library serve paths all read their bytes through it.
    agent.Answer(AgentOp::OpenForRead, [](const AgentFrame& request) {
        AgentFrame reply;
        const std::string path = request.strings.empty() ? std::string() : request.strings.front();
        std::wstring wide;
        if (!ce::frontend::agent::Utf8ToWide(path, wide)) {
            reply.status = AgentStatus::Refused;
            reply.strings = {"The path could not be opened as the desktop user."};
            return reply;
        }
        const HANDLE file = CreateFileW(wide.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) {
            reply.status = AgentStatus::Refused;
            reply.strings = {"The path could not be opened as the desktop user."};
            return reply;
        }
        const std::string extension = LowerExtension(path);
        std::string type = "application/octet-stream";
        if (extension == ".html")
            type = "text/html";
        else if (extension == ".png")
            type = "image/png";
        else if (extension == ".avif")
            type = "image/avif";
        else if (extension == ".mp4")
            type = "video/mp4";
        else if (extension == ".mov")
            type = "video/quicktime";
        else if (extension == ".mkv")
            type = "video/x-matroska";
        reply.status = AgentStatus::Ok;
        reply.fields = {static_cast<int64_t>(reinterpret_cast<intptr_t>(file)), 0};
        reply.strings = {path, type};
        return reply;
    });
    ce::frontend::agent::AgentProbeMediaOptions probe_options;
    ce::frontend::agent::AgentPathRefusal probe_refusal = ce::frontend::agent::AgentPathRefusal::None;
    (void)probe_options.roots.Add(ReplayPath().parent_path().wstring(), probe_refusal);
    auto real_probe = std::make_shared<ce::frontend::agent::AgentProbeMedia>(std::move(probe_options));
    agent.Answer(AgentOp::ProbeMedia, [real_probe](const AgentFrame& request) {
        const std::string path = request.strings.empty() ? std::string() : request.strings.front();
        if (IsReplay(path))
            return real_probe->ProbeMedia(request);
        AgentFrame reply;
        reply.status = AgentStatus::Ok;
        const std::string extension = LowerExtension(path);
        const bool video = extension == ".mkv" || extension == ".mp4" || extension == ".mov";
        // A recording the fixture does not decode: the numbers are the ones the step asserts, and the container word is
        // the demuxer's own, which is what the probe op answers with. The recording carries two audio tracks, so the
        // lightbox's switcher has a choice to offer - which is what the step drives.
        reply.fields = {video ? 61234 : 0, video ? 1920 : 0, video ? 1080 : 2, video ? 1 : 0, video ? 1 : 0,
                        video ? 2 : 0};
        reply.strings = {path, video ? std::string("matroska") : std::string("png_pipe")};
        if (video) {
            reply.strings.push_back("0|aac|2|48000|und|System audio");
            reply.strings.push_back("1|flac|1|48000|eng|Track 2");
        }
        return reply;
    });
    agent.Refuse(AgentOp::Thumbnail, AgentStatus::Refused,
                 "The thumbnail could not be made for this file (Win32 1392).");
    return folders;
}

// The four actions, recorded and answered the way the agent's bodies do: a rename names the path it moved to, a recycle
// the bytes the item occupied, and a reveal and an open the path the shell was handed.
inline void ScriptActions(FakeAgent& agent, const std::shared_ptr<Actions>& actions) {
    // The real AgentMediaSegment runs for `kReplay` (a real decodable multi-track Matroska file) writing into the
    // fixture's own temp cache folder; `kRecording` keeps the "not implemented" refusal so test_8g continues pinning
    // the fallback path. Both record the audio selection requested.
    ce::frontend::agent::AgentMediaSegmentOptions segment_options;
    ce::frontend::agent::AgentPathRefusal segment_refusal = ce::frontend::agent::AgentPathRefusal::None;
    (void)segment_options.roots.Add(ReplayPath().parent_path().wstring(), segment_refusal);
    segment_options.cache_dir = SegmentCacheRoot().wstring();
    auto real_segment = std::make_shared<ce::frontend::agent::AgentMediaSegment>(std::move(segment_options));
    agent.Answer(AgentOp::MediaSegment, [actions, real_segment](const AgentFrame& request) {
        {
            std::lock_guard<std::mutex> lock(actions->mutex);
            actions->segments.push_back(request.fields.size() > 4 ? std::to_string(request.fields[4]) : "-");
        }
        const std::string path = request.strings.empty() ? std::string() : request.strings.front();
        if (IsReplay(path))
            return real_segment->MediaSegment(request);
        return MakeAgentRefusal(HeaderOf(request), AgentStatus::NotImplementedInThisBuild,
                                "Reading a media segment as the desktop user is not implemented in this build.");
    });
    agent.Answer(AgentOp::Reveal, [actions](const AgentFrame& request) {
        AgentFrame reply;
        const std::string path = request.strings.empty() ? std::string() : request.strings.front();
        {
            std::lock_guard<std::mutex> lock(actions->mutex);
            actions->reveals.push_back(path);
        }
        reply.status = AgentStatus::Ok;
        reply.strings = {path};
        return reply;
    });
    // The real double-click, recorded apart from reveal's so a browser step can tell the two presses apart.
    agent.Answer(AgentOp::OpenExternal, [actions](const AgentFrame& request) {
        AgentFrame reply;
        const std::string path = request.strings.empty() ? std::string() : request.strings.front();
        {
            std::lock_guard<std::mutex> lock(actions->mutex);
            actions->opens.push_back(path);
        }
        reply.status = AgentStatus::Ok;
        reply.strings = {path};
        return reply;
    });
    agent.Answer(AgentOp::Recycle, [actions](const AgentFrame& request) {
        AgentFrame reply;
        const std::string path = request.strings.empty() ? std::string() : request.strings.front();
        {
            std::lock_guard<std::mutex> lock(actions->mutex);
            actions->recycles.push_back(path);
        }
        std::error_code error;
        const auto size = std::filesystem::file_size(std::filesystem::path(path), error);
        reply.status = AgentStatus::Ok;
        reply.fields = {error ? 0 : static_cast<int64_t>(size)};
        reply.strings = {path};
        return reply;
    });
    agent.Answer(AgentOp::Rename, [actions](const AgentFrame& request) {
        AgentFrame reply;
        const std::string target = request.strings.size() > 1 ? request.strings[1] : std::string();
        {
            std::lock_guard<std::mutex> lock(actions->mutex);
            actions->renames.push_back(target);
        }
        reply.status = AgentStatus::Ok;
        reply.strings = {target};
        return reply;
    });
}

inline void RemoveFixture() {
    std::error_code ignored;
    std::filesystem::remove_all(FixtureRoot(), ignored);
}

}  // namespace ce::test_webui_library_browser
