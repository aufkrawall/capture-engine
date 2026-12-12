// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The Library page's two serve paths of webui_media_api.h (see webui_media_routes.h for what they own): one bounded
// byte range of a file the agent opened, and one fragmented-MP4 segment the agent wrote.
#include "frontend/webui/webui_media_api.h"
#include "frontend/webui/webui_media_routes.h"

#include <windows.h>

#include "frontend/agent/agent_cache_folder.h"
#include "frontend/agent/agent_link.h"
#include "frontend/agent/discovery_sources.h"
#include "frontend/webui/webui_agent_cache_file.h"
#include "frontend/webui/webui_library_internal.h"
#include "frontend/webui/webui_router.h"

#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace ce::frontend::webui {
namespace {

using namespace media_api;

constexpr std::string_view kMediaRoute = kMediaPath.substr(1);
constexpr std::string_view kSegmentRoute = kSegmentPath.substr(1);

// The two paths as the router hands them over: relative to the session prefix and without the leading '/'.
const std::string* FindParameter(const std::vector<std::pair<std::string, std::string>>& pairs, std::string_view name) {
    for (const auto& pair : pairs) {
        if (pair.first == name)
            return &pair.second;
    }
    return nullptr;
}

// A decimal number and nothing else: no sign, no blank, no exponent, and no more than nineteen digits (a value that
// fits a signed 64-bit count). The query decoder already removed the control bytes, so the question left is whether
// the text is a number this route can hold.
bool ReadDecimal(std::string_view text, int64_t& out) {
    if (text.empty() || text.size() > 19)
        return false;
    int64_t value = 0;
    for (const char character : text) {
        if (character < '0' || character > '9')
            return false;
        value = value * 10 + static_cast<int64_t>(character - '0');
        if (value < 0)
            return false;  // past INT64_MAX: the text is a number no bound of this route admits anyway
    }
    out = value;
    return true;
}

// The same reader with a leading '-' allowed, for the one parameter whose values are negative: the audio selection's -1
// and -2. A '+' is refused like any other character, because a page builds this query itself.
bool ReadSignedDecimal(std::string_view text, int64_t& out) {
    if (!text.empty() && text.front() == '-') {
        int64_t value = 0;
        if (!ReadDecimal(text.substr(1), value))
            return false;
        out = -value;
        return true;
    }
    return ReadDecimal(text, out);
}

enum class RangeKind {
    Ok,
    Unreadable,    // a header this address cannot read: no unit, several ranges, a last byte before the first
    Unsatisfiable  // a range the file cannot answer: past its end, or a suffix of nothing
};

struct RangeAnswer {
    RangeKind kind = RangeKind::Ok;
    uint64_t first = 0;
    uint64_t last = 0;  // inclusive, inside the file and at most kMaxRangeBytes long
};

// The three forms of one range, over a file of `size` bytes: `bytes=a-b`, `bytes=a-` and `bytes=-n`. One range per
// request, which is why a comma is a refusal rather than a list to coalesce - a multipart answer is a second contract
// no page of this one asks for. A request with no Range header at all is `bytes=0-`, because this address has no
// whole-file answer (webui_media_api.h) and a page that asks for nothing in particular still has to be told where the
// next piece begins.
RangeAnswer ParseRange(std::string_view text, uint64_t size) {
    RangeAnswer answer;
    constexpr std::string_view kPrefix = "bytes=";
    if (text.empty())
        text = "bytes=0-";
    if (text.substr(0, kPrefix.size()) == kPrefix)
        text.remove_prefix(kPrefix.size());
    else
        answer.kind = RangeKind::Unreadable;
    if (answer.kind != RangeKind::Ok)
        return answer;
    if (text.find(',') != std::string_view::npos) {
        answer.kind = RangeKind::Unreadable;
        return answer;
    }
    const size_t dash = text.find('-');
    if (dash == std::string_view::npos || text.find('-', dash + 1) != std::string_view::npos) {
        answer.kind = RangeKind::Unreadable;
        return answer;
    }
    const std::string_view left = text.substr(0, dash);
    const std::string_view right = text.substr(dash + 1);
    if (left.empty()) {
        int64_t suffix = 0;
        if (!ReadDecimal(right, suffix)) {
            answer.kind = RangeKind::Unreadable;
            return answer;
        }
        if (suffix == 0 || size == 0) {
            // A suffix of nothing names no byte; the same answer a range past the end gets, because the caller's fix
            // is the same one: ask inside the file.
            answer.kind = RangeKind::Unsatisfiable;
            return answer;
        }
        answer.first = size > static_cast<uint64_t>(suffix) ? size - static_cast<uint64_t>(suffix) : 0;
        answer.last = size - 1;
    } else {
        int64_t first = 0;
        if (!ReadDecimal(left, first)) {
            answer.kind = RangeKind::Unreadable;
            return answer;
        }
        if (static_cast<uint64_t>(first) >= size) {
            answer.kind = RangeKind::Unsatisfiable;
            return answer;
        }
        answer.first = static_cast<uint64_t>(first);
        if (right.empty()) {
            answer.last = size - 1;
        } else {
            int64_t last = 0;
            if (!ReadDecimal(right, last)) {
                answer.kind = RangeKind::Unreadable;
                return answer;
            }
            if (last < first) {
                answer.kind = RangeKind::Unreadable;
                return answer;
            }
            answer.last = static_cast<uint64_t>(last) < size ? static_cast<uint64_t>(last) : size - 1;
        }
    }
    // The bound the answer's own body has to live in. A range wider than one answer is cut here and the Content-Range
    // says what went out, so the page continues from where this answer ended instead of from where it asked.
    if (answer.last - answer.first + 1 > kMaxRangeBytes)
        answer.last = answer.first + kMaxRangeBytes - 1;
    return answer;
}

// The owner of a handle whose lifetime this file owns, used for the duplicated file and for the segment file.
struct HandleCloser {
    void operator()(void* handle) const {
        if (handle != nullptr && handle != INVALID_HANDLE_VALUE)
            CloseHandle(static_cast<HANDLE>(handle));
    }
};
using FileHandle = std::unique_ptr<void, HandleCloser>;

FileHandle Adopt(HANDLE handle) {
    if (handle == nullptr || handle == INVALID_HANDLE_VALUE)
        return FileHandle();
    return FileHandle(handle);
}

// Reads `length` bytes at `offset` into `out`. Short reads are reported as the length they produced: the caller decides
// whether a file that shrank under it is an answer or a failure.
uint64_t ReadAt(HANDLE file, uint64_t offset, uint64_t length, std::string& out) {
    LARGE_INTEGER position = {};
    position.QuadPart = static_cast<LONGLONG>(offset);
    if (SetFilePointerEx(file, position, nullptr, FILE_BEGIN) == FALSE)
        return 0;
    out.assign(static_cast<size_t>(length), '\0');
    size_t done = 0;
    while (done < out.size()) {
        DWORD read = 0;
        const DWORD want = static_cast<DWORD>(out.size() - done);
        if (ReadFile(file, out.data() + done, want, &read, nullptr) == FALSE)
            return done;
        if (read == 0)
            break;
        done += read;
    }
    out.resize(done);
    return done;
}

// The file's length, which is the one number a Content-Range needs and the one nothing on the wire is trusted for.
bool SizeOf(HANDLE file, uint64_t& out) {
    LARGE_INTEGER size = {};
    if (GetFileSizeEx(file, &size) == FALSE || size.QuadPart < 0)
        return false;
    out = static_cast<uint64_t>(size.QuadPart);
    return true;
}

// One sentence per answer, none of them carrying the path the request named: this route logs nothing and answers
// nothing that a screenshot of the page would turn into a file name.
void WriteAgentFailure(HttpResponse& out, int status, std::string_view code, std::string_view sentence) {
    WebUiRouter::WriteError(out, status, code, sentence);
}

// The answer for "the agent is not running", in the seam's own words: a session whose agent refused to start says why.
void WriteNoAgent(HttpResponse& out, const std::string& sentence) {
    WebUiRouter::WriteError(out, 503, kNoAgentCode,
                            sentence.empty() ? "The desktop-user agent is not running." : sentence);
}

// The agent's open_for_read answer, as far as this route reads it: the handle value, and the content type of the
// container that was opened. The canonical path and the write time are the page's business, not this route's.
struct OpenAnswer {
    int64_t handle = 0;
    std::string content_type;
};

bool ReadOpenAnswer(const agent::AgentFrame& reply, OpenAnswer& out) {
    if (reply.fields.size() < 2 || reply.strings.size() < 2)
        return false;
    if (reply.fields[0] <= 0 || reply.strings[1].empty())
        return false;
    out.handle = reply.fields[0];
    out.content_type = reply.strings[1];
    return true;
}

bool IsNativeContainer(std::string_view content_type) {
    return content_type == kMp4ContainerType || content_type == kMovContainerType;
}

// The agent's media_segment answer, as far as this route reads it: the byte count, the sealed flag and the file the
// agent wrote. `index` is the request's own, because the reply's shape has no field for it.
struct SegmentAnswer {
    uint64_t bytes = 0;
    bool sealed = false;
    std::string file;
};

bool ReadSegmentAnswer(const agent::AgentFrame& reply, SegmentAnswer& out) {
    if (reply.fields.size() < 2 || reply.strings.size() < 2)
        return false;
    if (reply.fields[0] < 0 || static_cast<uint64_t>(reply.fields[0]) > kMaxSegmentBytes)
        return false;
    if (reply.fields[1] != 0 && reply.fields[1] != 1)
        return false;
    if (reply.strings[1].empty())
        return false;
    out.bytes = static_cast<uint64_t>(reply.fields[0]);
    out.sealed = reply.fields[1] == 1;
    out.file = reply.strings[1];
    return true;
}

// The refusal a request's own parameters earn: one code and one sentence, so a page that computes its query wrongly
// reads what it got wrong rather than an empty player.
struct SegmentRequest {
    std::string path;
    int64_t start = 0;
    int64_t end = 0;
    int64_t index = 0;
    int64_t count = 0;
    // The op's field 4, and whether the page sent it at all: a request without one is answered with the four fields it
    // always carried, so an older page keeps the answer it had.
    int64_t audio = kAudioFileOwn;
    bool has_audio = false;
};

bool ReadSegmentRequest(const std::vector<std::pair<std::string, std::string>>& pairs, SegmentRequest& out,
                        HttpResponse& response) {
    const std::string* path = FindParameter(pairs, kPathParameter);
    if (path == nullptr || path->empty() || path->size() > kMaxPathBytes) {
        WebUiRouter::WriteError(response, 400, kInvalidPathCode,
                                "The request did not carry a path this address can read.");
        return false;
    }
    int64_t values[4] = {};
    const std::string_view names[4] = {kStartParameter, kEndParameter, kIndexParameter, kCountParameter};
    for (size_t index = 0; index < 4; ++index) {
        const std::string* text = FindParameter(pairs, names[index]);
        if (text == nullptr || !ReadDecimal(*text, values[index])) {
            WebUiRouter::WriteError(response, 400, kInvalidSegmentCode,
                                    "A segment request carries start, end, index and count as whole numbers.");
            return false;
        }
    }
    const int64_t start = values[0];
    const int64_t end = values[1];
    const int64_t index = values[2];
    const int64_t count = values[3];
    // The audio selection is optional, and the two values below -2 are the only ones this route can call impossible
    // without knowing the file: an ordinal past the last track is the agent's refusal, because only it has the file.
    int64_t audio = kAudioFileOwn;
    bool has_audio = false;
    if (const std::string* text = FindParameter(pairs, kAudioParameter)) {
        if (!ReadSignedDecimal(*text, audio) || audio < kAudioMixed) {
            WebUiRouter::WriteError(response, 400, kInvalidSegmentCode,
                                    "The audio is -1 for the recording's own, -2 for a mix of every track, or a track "
                                    "number the probe reported.");
            return false;
        }
        has_audio = true;
    }
    if (count < 1 || count > kMaxSegmentCount) {
        WebUiRouter::WriteError(response, 400, kInvalidSegmentCode,
                                "A range is split into 1 to " + std::to_string(kMaxSegmentCount) + " segments.");
        return false;
    }
    if (index < 0 || index > count) {
        WebUiRouter::WriteError(response, 400, kInvalidSegmentCode,
                                "Index 0 is the init segment and 1 to count are the media segments.");
        return false;
    }
    if (start < 0 || end <= start) {
        WebUiRouter::WriteError(response, 400, kInvalidSegmentCode,
                                "The range has to end after it starts, in milliseconds.");
        return false;
    }
    if (end - start > count * kMaxSegmentSpanMs) {
        WebUiRouter::WriteError(response, 400, kInvalidSegmentCode,
                                "One segment covers at most " + std::to_string(kMaxSegmentSpanMs) +
                                    " milliseconds, so split the range into more segments.");
        return false;
    }
    out.path = *path;
    out.start = start;
    out.end = end;
    out.index = index;
    out.count = count;
    out.audio = audio;
    out.has_audio = has_audio;
    return true;
}

}  // namespace

WebUiMediaRoutes::WebUiMediaRoutes(RuntimeFacade& runtime, std::wstring segment_cache_root, LogSink log)
    : runtime_(runtime),
      segment_cache_root_(segment_cache_root.empty() ? agent::DefaultSegmentCacheRoot() : std::move(segment_cache_root)),
      log_(std::move(log)) {}

void WebUiMediaRoutes::LogSegmentRead(AgentCacheRead read) {
    if (!log_)
        return;
    const char* reason = AgentCacheReadName(read);
    const int64_t now = static_cast<int64_t>(GetTickCount64());
    ::ce::frontend::ChangeGate::Verdict verdict;
    {
        std::lock_guard<std::mutex> lock(log_mutex_);
        verdict = read_gate_.Observe(reason, reason, now);
    }
    if (!verdict)
        return;
    // A file outside the cache is the one answer an honest agent never gives, so it is the one logged as an error.
    log_(read == AgentCacheRead::Outside ? 2 : 1, std::string("[WebUI.Media] segment read refused: ") + reason +
                                                      ::ce::frontend::SuppressedNote(verdict.suppressed));
}

bool WebUiMediaRoutes::Handle(const HttpRequest& request, std::string_view path, HttpResponse& out) {
    if (!path.empty() && path.front() == '/')
        path.remove_prefix(1);
    const bool media = path == kMediaRoute;
    if (!media && path != kSegmentRoute)
        return false;
    // Both addresses answer GET only. HEAD is served like GET and the serializer drops the body, so a page can ask
    // what a range would cost without reading it.
    if (request.method != "GET" && request.method != "HEAD") {
        WebUiRouter::WriteError(out, 405, "method_not_allowed", "This address only answers GET.");
        return true;
    }
    if (media)
        HandleMedia(request, out);
    else
        HandleSegment(request, out);
    return true;
}

void WebUiMediaRoutes::HandleMedia(const HttpRequest& request, HttpResponse& out) {
    const std::vector<std::pair<std::string, std::string>> pairs = ParseQuery(request.query);
    const std::string* path = FindParameter(pairs, kPathParameter);
    if (path == nullptr || path->empty() || path->size() > kMaxPathBytes) {
        WebUiRouter::WriteError(out, 400, kInvalidPathCode, "The request did not carry a path this address can read.");
        return;
    }
    if (library_detail::IsCaptureBeingWritten(runtime_, *path)) {
        library_detail::WriteInProgress(out, log_, "media", *path);
        return;
    }
    // The file is the desktop user's to open, so the agent opens it and the tray takes the handle over: this route
    // never calls CreateFileW on a path a query named (invariant 3).
    agent::AgentLink* link = runtime_.Agent();
    if (link == nullptr) {
        WriteNoAgent(out, std::string());
        return;
    }
    agent::AgentFrame open_request = agent::MakeAgentRequest(agent::AgentOp::OpenForRead, NextRequestId());
    open_request.fields.push_back(0);
    open_request.strings.push_back(*path);
    const agent::AgentFrame open_reply = link->Call(open_request);
    switch (open_reply.status) {
        case agent::AgentStatus::Ok:
            break;
        case agent::AgentStatus::Unavailable:
            WriteNoAgent(out, open_reply.strings.empty() ? std::string() : open_reply.strings.front());
            return;
        case agent::AgentStatus::NotImplementedInThisBuild:
            WriteAgentFailure(out, 501, kNotImplementedCode,
                              open_reply.strings.empty() ? "This build cannot open a file as the desktop user."
                                                         : open_reply.strings.front());
            return;
        case agent::AgentStatus::Refused:
            // The route's own sentence, and the one place a path could leak: the agent's refusal facts are about the
            // file the person picked, so nothing it said about the path travels into an answer a page could show.
            WriteAgentFailure(out, 404, kMediaUnavailableCode,
                              "That file could not be opened (access denied or unavailable).");
            return;
        case agent::AgentStatus::Internal:
            WriteAgentFailure(out, 502, kMediaReadFailedCode, "The desktop-user agent could not open that file.");
            return;
    }
    OpenAnswer opened;
    if (!ReadOpenAnswer(open_reply, opened)) {
        WriteAgentFailure(out, 502, kMediaUnreadableCode, "The agent answered a frame this build cannot read.");
        return;
    }
    if (!IsNativeContainer(opened.content_type)) {
        // The page picks the native path by container, and this address serves the two containers it names. Serving a
        // third would be answering a request the page cannot play.
        WriteAgentFailure(out, 415, kUnsupportedTypeCode, "This address plays MP4 and MOV files.");
        return;
    }
    FileHandle file = Adopt(link->DuplicateFileHandle(opened.handle));
    if (!file) {
        WriteAgentFailure(out, 502, kMediaReadFailedCode, "The server could not take the agent's file over.");
        return;
    }
    uint64_t size = 0;
    if (!SizeOf(file.get(), size)) {
        WriteAgentFailure(out, 500, kMediaReadFailedCode, "That file's length could not be read.");
        return;
    }
    // A request without a Range header asks for the whole representation, which this address answers as a range from
    // its first byte: the contract has no unbounded answer, so a page always learns where to continue.
    const RangeAnswer range = ParseRange(request.Header(kRangeHeader), size);
    if (range.kind != RangeKind::Ok) {
        out.SetHeader(kContentRangeHeader, std::string(kBytesUnit) + " */" + std::to_string(size));
        out.SetHeader(kAcceptRangesHeader, kBytesUnit);
        const bool unreadable = range.kind == RangeKind::Unreadable;
        WebUiRouter::WriteError(
            out, 416, unreadable ? kInvalidRangeCode : kUnsatisfiableRangeCode,
            unreadable ? "A range is written bytes=<first>-<last>, one range per request."
                       : "This file is " + std::to_string(size) + " bytes long, so that range cannot be answered.");
        return;
    }
    std::string body;
    const uint64_t wanted = range.last - range.first + 1;
    const uint64_t read = ReadAt(file.get(), range.first, wanted, body);
    if (read == 0 || read != wanted) {
        // The file shrank, or the kernel refused past the first byte: an answer whose Content-Range promises bytes this
        // body does not carry is worse than a sentence.
        WriteAgentFailure(out, 500, kMediaReadFailedCode, "The file changed while it was being read.");
        return;
    }
    out.status = 206;
    out.SetHeader("Content-Type", opened.content_type);
    out.SetHeader(kAcceptRangesHeader, kBytesUnit);
    out.SetHeader(kContentRangeHeader, std::string(kBytesUnit) + " " + std::to_string(range.first) + "-" +
                                           std::to_string(range.last) + "/" + std::to_string(size));
    out.body = std::move(body);
}

void WebUiMediaRoutes::HandleSegment(const HttpRequest& request, HttpResponse& out) {
    const std::vector<std::pair<std::string, std::string>> pairs = ParseQuery(request.query);
    SegmentRequest segment;
    if (!ReadSegmentRequest(pairs, segment, out))
        return;
    if (library_detail::IsCaptureBeingWritten(runtime_, segment.path)) {
        library_detail::WriteInProgress(out, log_, "segment", segment.path);
        return;
    }
    agent::AgentLink* link = runtime_.Agent();
    if (link == nullptr) {
        WriteNoAgent(out, std::string());
        return;
    }
    agent::AgentFrame segment_request = agent::MakeAgentRequest(agent::AgentOp::MediaSegment, NextRequestId());
    segment_request.fields.push_back(segment.start);
    segment_request.fields.push_back(segment.end);
    segment_request.fields.push_back(segment.index);
    segment_request.fields.push_back(segment.count);
    // The selection travels as the op's fifth field and only when the page named one: a request without it is the
    // four-field request this op accepted before the field existed, and both ends still agree about it.
    if (segment.has_audio)
        segment_request.fields.push_back(segment.audio);
    segment_request.strings.push_back(segment.path);
    const agent::AgentFrame reply = link->Call(segment_request);
    switch (reply.status) {
        case agent::AgentStatus::Ok:
            break;
        case agent::AgentStatus::Unavailable:
            WriteNoAgent(out, reply.strings.empty() ? std::string() : reply.strings.front());
            return;
        case agent::AgentStatus::NotImplementedInThisBuild:
            // A build without FFmpeg answers here, with the op's own sentence: the page then falls back to opening the
            // file in the person's own player, which is the plan's stated fallback.
            WriteAgentFailure(
                out, 501, kNotImplementedCode,
                reply.strings.empty() ? "This build cannot produce media segments." : reply.strings.front());
            return;
        case agent::AgentStatus::Refused: {
            const std::string_view code =
                agent::AgentRefusalCodeOf(reply) == agent::AgentRefusalCode::SegmentTooLarge ? kSegmentTooLargeCode
                                                                                             : kSegmentRefusedCode;
            WriteAgentFailure(
                out, 422, code,
                reply.strings.empty() ? "Capture Engine could not read that part of the file." : reply.strings.front());
            return;
        }
        case agent::AgentStatus::Internal:
            WriteAgentFailure(out, 502, kSegmentFailedCode, "The desktop-user agent could not build that segment.");
            return;
    }
    SegmentAnswer answer;
    if (!ReadSegmentAnswer(reply, answer)) {
        WriteAgentFailure(out, 502, kSegmentUnreadableCode, "The agent answered a frame this build cannot read.");
        return;
    }
    // The file is read with this process's token, which may be an administrator's: the path the agent answered is
    // proven to be a single-link file inside this process's own segment cache before a byte of it is read
    // (webui_agent_cache_file.h), so neither a reply nor a link planted in the user-writable cache can name another file.
    std::string body;
    const AgentCacheRead read =
        ReadAgentCacheFile(agent::WideFromUtf8(answer.file), segment_cache_root_, answer.bytes, kMaxSegmentBytes, body);
    if (read != AgentCacheRead::Ok) {
        LogSegmentRead(read);
        WriteAgentFailure(out, 502, kSegmentFailedCode, "The segment the agent wrote could not be read back.");
        return;
    }
    out.status = 200;
    out.SetHeader("Content-Type", kMp4ContentType);
    out.SetHeader(kSegmentIndexHeader, std::to_string(segment.index));
    out.SetHeader(kSegmentSealedHeader, answer.sealed ? "1" : "0");
    out.body = std::move(body);
}

}  // namespace ce::frontend::webui
