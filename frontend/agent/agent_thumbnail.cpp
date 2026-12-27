// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/agent/agent_thumbnail.h"

#include <windows.h>

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace ce::frontend::agent {
namespace {

// The bytes of a cached picture this body reads to learn its size: a PNG's IHDR sits in the first 24 bytes and the
// first JPEG frame header of anything WIC writes is inside the first kilobytes. The bound is what keeps a corrupted
// cache file from making a hit read it end to end.
constexpr size_t kCachedHeadBytes = 64 * 1024;

bool HasArguments(const AgentFrame& request, size_t fields, size_t strings) {
    return request.fields.size() >= fields && request.strings.size() >= strings;
}

// The width a request is answered at: the largest of kThumbnailWidths that does not exceed it, or the smallest of them
// for a request below the set. It is a clamp and not a refusal because every value names the same picture at another
// size, and the set is what bounds the number of files one recording can occupy.
uint32_t ClampWidth(uint32_t requested) {
    uint32_t answer = kThumbnailWidths[0];
    for (size_t index = 0; index < kThumbnailWidthCount; ++index) {
        if (kThumbnailWidths[index] <= requested)
            answer = kThumbnailWidths[index];
    }
    return answer;
}

}  // namespace

AgentThumbnailOptions AgentThumbnailDefaults(AgentRoots roots) {
    AgentThumbnailOptions options;
    options.roots = std::move(roots);
    options.shell = ShellThumbnail;
    options.decode = DecodeKeyframe;
    options.encode = EncodeImage;
    return options;
}

AgentThumbnail::AgentThumbnail(AgentThumbnailOptions options)
    : options_(std::move(options)),
      cache_({options_.cache_root, options_.cache_bytes, options_.log}),
      builder_(options_.shell, options_.decode, options_.encode) {}

void AgentThumbnail::Install(AgentService& service) {
    service.SetHandler(AgentOp::Thumbnail, [this](const AgentFrame& request) { return Thumbnail(request); });
}

AgentFrame AgentThumbnail::Reply(const AgentFrame& request, std::vector<int64_t> fields,
                                 std::vector<std::string> strings) const {
    AgentFrame reply;
    reply.request_id = request.request_id;
    reply.op = request.op;
    reply.status = AgentStatus::Ok;
    reply.fields = std::move(fields);
    reply.strings = std::move(strings);
    return reply;
}

int64_t AgentThumbnail::NowMs() const {
    if (options_.now_ms)
        return options_.now_ms();
    return static_cast<int64_t>(GetTickCount64());
}

void AgentThumbnail::LogRefusal(const AgentFrame& request, const char* reason, int code, bool from_win32) {
    if (!options_.log)
        return;
    const std::string op = AgentOpName(static_cast<uint16_t>(request.op));
    std::string value(reason);
    if (code != 0)
        value += from_win32 ? " (Win32 " + std::to_string(code) + ")" : " (av " + std::to_string(code) + ")";
    const auto verdict = refusal_gate_.Observe(op + "/" + reason, value, NowMs());
    if (!verdict)
        return;
    options_.log(1, "op " + op + " refused: " + value + ::ce::frontend::SuppressedNote(verdict.suppressed));
}

AgentFrame AgentThumbnail::Refuse(const AgentFrame& request, const AgentPathAnswer& answer) {
    std::string sentence = AgentPathRefusalSentence(answer.refusal);
    if (answer.win32 != 0)
        sentence += " (Win32 " + std::to_string(answer.win32) + ")";
    LogRefusal(request, AgentPathRefusalName(answer.refusal), static_cast<int>(answer.win32), true);
    return MakeAgentRefusal(HeaderOf(request), AgentStatus::Refused, sentence);
}

AgentFrame AgentThumbnail::Refuse(const AgentFrame& request, AgentStatus status, const char* reason,
                                  std::string_view sentence) {
    LogRefusal(request, reason, 0);
    return MakeAgentRefusal(HeaderOf(request), status, sentence);
}

bool AgentThumbnail::BoxOf(int64_t requested_width, int64_t requested_height, uint32_t& width, uint32_t& height) const {
    if (requested_width < 0)
        return false;
    // 0 is the page saying "the tile's own width", which is the default; every other value is clamped to the set.
    const int64_t asked = requested_width == 0 ? static_cast<int64_t>(kDefaultThumbnailWidth) : requested_width;
    width = ClampWidth(static_cast<uint32_t>(asked));
    if (requested_height <= 0) {
        height = width;
    } else {
        // Twice the width is the tallest box a tile asks for (a poster in a column), and it is what keeps a page from
        // asking for a 96x4096 picture of every file in a folder.
        height = static_cast<uint32_t>((std::min)(requested_height, static_cast<int64_t>(width) * 2));
    }
    return true;
}

bool AgentThumbnail::KeyOf(const AgentPathAnswer& answer, uint32_t box_width, uint32_t box_height, ThumbnailKey& key) {
    BY_HANDLE_FILE_INFORMATION info = {};
    if (answer.handle.get() == nullptr || !GetFileInformationByHandle(answer.handle.get(), &info))
        return false;
    key.volume_serial = info.dwVolumeSerialNumber;
    key.file_index = (static_cast<uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
    key.size_bytes = (static_cast<uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
    // The time is the one admission already read for the answer, so the key and the file the reply describes cannot
    // disagree about when it was written.
    key.mtime_unix_ms = answer.last_write_unix_ms;
    key.box_width = box_width;
    key.box_height = box_height;
    return true;
}

bool AgentThumbnail::CachedSize(const std::wstring& path, uint32_t& width, uint32_t& height) {
    width = 0;
    height = 0;
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    std::string head(kCachedHeadBytes, '\0');
    DWORD received = 0;
    const BOOL read = ::ReadFile(file, head.data(), static_cast<DWORD>(head.size()), &received, nullptr);
    CloseHandle(file);
    if (read == FALSE)
        return false;
    head.resize(received);
    return ReadImageSize(head, width, height);
}

void AgentThumbnail::Settle(const ThumbnailBuild& build) {
    if (build.result == ThumbnailBuildResult::Written) {
        cache_.Commit(build.path, build.bytes);
        if (options_.log) {
            options_.log(0, "thumbnail ok: " + std::to_string(build.width) + "x" + std::to_string(build.height) + " " +
                                (build.png ? "png" : "jpeg") + " " + std::to_string(build.bytes) + " bytes, from " +
                                (build.from_shell ? "shell" : "keyframe"));
        }
        return;
    }
    const bool no_picture = build.result == ThumbnailBuildResult::NoPicture;
    if (no_picture)
        cache_.RememberNoPicture(build.key, NowMs());
    if (options_.log)
        options_.log(no_picture ? 1 : 2, "op thumbnail: " + build.why);
}

AgentFrame AgentThumbnail::Thumbnail(const AgentFrame& request) {
    if (!HasArguments(request, 3, 1))
        return Refuse(request, AgentStatus::Refused, "shape",
                      "The request did not carry the size and the path this operation needs.");
    uint32_t box_width = 0;
    uint32_t box_height = 0;
    if (!BoxOf(request.fields[0], request.fields[1], box_width, box_height))
        return Refuse(request, AgentStatus::Refused, "size",
                      "A thumbnail box needs a width and a height that are not negative.");
    // The same admission the file operations and the media probe use, asking for the bytes because a picture is decoded
    // from them: a path outside the roots, a link, a device spelling or a folder is answered by that rule alone.
    AgentPathAnswer answer = AdmitExistingPath(options_.roots, request.strings[0], AgentPathKind::File);
    if (!answer.ok())
        return Refuse(request, answer);
    if (answer.size_bytes > kMaxProbeBytes) {
        const std::string bound = std::to_string(kMaxProbeBytes / (1024ull * 1024ull * 1024ull));
        return Refuse(request, AgentStatus::Refused, "too_large",
                      "This file is larger than " + bound + " GiB, so it cannot be a capture.");
    }
    ThumbnailKey key;
    if (!KeyOf(answer, box_width, box_height, key))
        return Refuse(request, AgentStatus::Refused, "identity",
                      "The file's own identity could not be read, so no picture can be cached for it.");
    // The page's own idea of the file's age is a symptom, never an input: a listing that has fallen behind the folder
    // is worth one gated line, and the picture is built for the file as it is now.
    if (request.fields[2] != 0 && request.fields[2] != key.mtime_unix_ms && options_.log) {
        const auto verdict = stale_gate_.Observe("thumbnail/stale", "listing older than the file", NowMs());
        if (verdict)
            options_.log(
                0, "op thumbnail: the page's write time is stale" + ::ce::frontend::SuppressedNote(verdict.suppressed));
    }
    if (!cache_ready_) {
        std::string why;
        if (!cache_.Prepare(why))
            return Refuse(request, AgentStatus::Internal, "cache",
                          why.empty() ? "The thumbnail cache could not be prepared." : why);
        cache_ready_ = true;
    }
    for (const ThumbnailBuild& finished : builder_.TakeFinished())
        Settle(finished);
    bool png = false;
    std::wstring path;
    uint64_t bytes = 0;
    // A picture that is being written stands in the cache under its name already, and is no hit yet.
    const bool building = builder_.Building(key);
    if (!building && cache_.Find(key, path, bytes, png)) {
        uint32_t width = 0;
        uint32_t height = 0;
        if (CachedSize(path, width, height)) {
            std::string utf8;
            if (!WideToUtf8(path, utf8))
                return Refuse(request, AgentStatus::Internal, "encode",
                              "The cached picture's path could not be described to the page.");
            if (options_.log) {
                options_.log(0, "thumbnail ok: " + std::to_string(width) + "x" + std::to_string(height) + " " +
                                    (png ? "png" : "jpeg") + " " + std::to_string(bytes) + " bytes, cached");
            }
            return Reply(request,
                         {static_cast<int64_t>(width), static_cast<int64_t>(height), static_cast<int64_t>(bytes)},
                         {std::move(utf8), png ? "png" : "jpeg"});
        }
        // A file that is there but carries no picture header is not an answer: the build below overwrites it, and a
        // cache entry that cannot be deleted is still one that can be replaced.
    }
    constexpr std::string_view kNoPicture =
        "Windows has no picture of this file and this build could not decode one.";
    const bool look_again = request.fields.size() > 3 && request.fields[3] != 0;
    if (!building && !look_again && cache_.HasNoPicture(key, NowMs()))
        return Refuse(request, AgentStatus::Refused, "no_picture", kNoPicture);
    const ThumbnailJob job = {key, answer.canonical, cache_.PathFor(key, true), cache_.PathFor(key, false)};
    if (job.png_path.empty() || job.jpeg_path.empty())
        return Refuse(request, AgentStatus::Internal, "cache", "The thumbnail cache folder could not be named.");
    const std::optional<ThumbnailBuild> build = builder_.Build(job, options_.answer_wait);
    if (!build) {
        const bool started = builder_.Building(key);
        LogRefusal(request, started ? "still_working" : "not_started", 0);
        return MakeAgentRefusal(HeaderOf(request), AgentStatus::Refused, "The picture of this file is not ready yet.",
                                started ? AgentRefusalCode::StillWorking : AgentRefusalCode::NotStarted);
    }
    Settle(*build);
    switch (build->result) {
        case ThumbnailBuildResult::NoPicture:
            return Refuse(request, AgentStatus::Refused, "no_picture", kNoPicture);
        case ThumbnailBuildResult::ScaleFailed:
            return Refuse(request, AgentStatus::Internal, "scale", "The picture could not be scaled for the page.");
        case ThumbnailBuildResult::EncodeFailed:
            return Refuse(request, AgentStatus::Internal, "encode",
                          "The picture could not be written to the thumbnail cache.");
        case ThumbnailBuildResult::Written:
            break;
    }
    std::string utf8_path;
    if (!WideToUtf8(build->path, utf8_path))
        return Refuse(request, AgentStatus::Internal, "encode",
                      "The cached picture's path could not be described to the page.");
    return Reply(request,
                 {static_cast<int64_t>(build->width), static_cast<int64_t>(build->height),
                  static_cast<int64_t>(build->bytes)},
                 {std::move(utf8_path), build->png ? "png" : "jpeg"});
}

}  // namespace ce::frontend::agent
