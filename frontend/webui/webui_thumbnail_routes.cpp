// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The Library thumbnail route of webui_thumbnail_api.h (see webui_thumbnail_routes.h for what it owns).
#include "frontend/webui/webui_thumbnail_routes.h"
#include "frontend/agent/agent_paths.h"

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "frontend/agent/agent_link.h"
#include "frontend/agent/agent_paths.h"
#include "frontend/agent/agent_protocol.h"
#include "frontend/agent/agent_thumbnail.h"
#include "frontend/agent/agent_thumbnail_cache.h"
#include "frontend/webui/webui_agent_cache_file.h"
#include "frontend/webui/webui_library_internal.h"
#include "frontend/webui/webui_router.h"
#include "frontend/webui/webui_thumbnail_api.h"

namespace ce::frontend::webui {
namespace {

using namespace ce::frontend::agent;

// The path as the router hands it over: relative to the session prefix and without the leading '/'.
constexpr std::string_view kThumbnailPath = thumbnail_api::kPath.substr(1);

// One query parameter, or nullptr when the request does not name it. ParseQuery keeps the first occurrence of a
// repeated name and drops what it cannot decode, so this cannot see two answers for one question.
const std::string* FindParameter(const std::vector<std::pair<std::string, std::string>>& pairs, std::string_view name) {
    for (const auto& pair : pairs) {
        if (pair.first == name)
            return &pair.second;
    }
    return nullptr;
}

// A decimal number and nothing else: no sign, no blank, no exponent. The query decoder already removed the control
// bytes, so the remaining question is whether the text is a number at all.
bool ReadDecimal(std::string_view text, uint32_t& out) {
    if (text.empty() || text.size() > 9)
        return false;
    uint32_t value = 0;
    for (const char character : text) {
        if (character < '0' || character > '9')
            return false;
        value = value * 10 + static_cast<uint32_t>(character - '0');
    }
    out = value;
    return true;
}

// A millisecond count, which may be 0 for "the page does not know". It is not used to build the picture - the agent
// reads the file's own time - so the only thing that matters here is that it is a number the wire can carry.
bool ReadMilliseconds(std::string_view text, int64_t& out) {
    if (text.empty() || text.size() > 19)
        return false;
    int64_t value = 0;
    for (const char character : text) {
        if (character < '0' || character > '9')
            return false;
        const int64_t digit = character - '0';
        if (value > (INT64_MAX - digit) / 10)
            return false;
        value = value * 10 + digit;
    }
    out = value;
    return true;
}

// One picture the agent answered: where it wrote it, which of the two encodings, and the size it really has.
struct Picture {
    std::wstring path;
    bool png = true;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t bytes = 0;
};

// The shape this build can serve, read out of the reply: the picture's size, its byte count, its type and its path. A
// reply that names a size the contract does not have, a type this build does not serve or a byte count over the bound
// is a protocol mismatch and not a refusal, which is why the caller answers it as the route's own failure.
bool ReadPicture(const AgentFrame& reply, Picture& out) {
    if (reply.fields.size() < 3 || reply.strings.size() < 2)
        return false;
    for (const int64_t value : reply.fields) {
        if (value <= 0 || value > static_cast<int64_t>(kMaxThumbnailImageBytes))
            return false;
    }
    out.width = static_cast<uint32_t>(reply.fields[0]);
    out.height = static_cast<uint32_t>(reply.fields[1]);
    out.bytes = static_cast<uint64_t>(reply.fields[2]);
    if (out.width > kMaxThumbnailEdge || out.height > kMaxThumbnailEdge)
        return false;
    if (reply.strings[1] == thumbnail_api::kPngType)
        out.png = true;
    else if (reply.strings[1] == thumbnail_api::kJpegType)
        out.png = false;
    else
        return false;
    if (reply.strings[0].empty() || !Utf8ToWide(reply.strings[0], out.path))
        return false;
    return true;
}

// The path the agent named, proven to be a file inside this process's cache folder, and its bytes. The proof is
// webui_agent_cache_file.h's, shared with the segment route so both read back what the agent wrote under one rule.
bool ReadCachedPicture(const Picture& picture, const std::wstring& cache_root, std::string& bytes, HttpResponse& out) {
    const AgentCacheRead read =
        ReadAgentCacheFile(picture.path, cache_root, picture.bytes, thumbnail_api::kMaxPictureBytes, bytes);
    switch (read) {
        case AgentCacheRead::Ok:
            return true;
        case AgentCacheRead::Outside:
            WebUiRouter::WriteError(out, 502, thumbnail_api::kAgentFailedCode,
                                    "The agent answered a picture outside this session's thumbnail cache.");
            return false;
        case AgentCacheRead::SizeMismatch:
            // The agent's own count is checked against the file: a reply that disagrees with what was written is one
            // this build cannot serve, and a route that trusted the number would size a buffer from the wire.
            WebUiRouter::WriteError(out, 502, thumbnail_api::kAgentFailedCode,
                                    "The agent answered a picture whose size does not match the file it wrote.");
            return false;
        case AgentCacheRead::Unopenable:
        case AgentCacheRead::ReadFailed:
            break;
    }
    WebUiRouter::WriteError(out, 502, thumbnail_api::kAgentFailedCode,
                            "The picture the agent built could not be read by this process.");
    return false;
}

}  // namespace

WebUiThumbnailRoutes::WebUiThumbnailRoutes(RuntimeFacade& runtime, std::wstring cache_root, LogSink log)
    : runtime_(runtime),
      cache_root_(cache_root.empty() ? DefaultThumbnailCacheRoot() : std::move(cache_root)),
      log_(std::move(log)) {}

bool WebUiThumbnailRoutes::Handle(const HttpRequest& request, std::string_view path, HttpResponse& out) {
    if (!path.empty() && path.front() == '/')
        path.remove_prefix(1);
    if (path != kThumbnailPath)
        return false;
    // GET only, as webui_thumbnail_api.h says: a picture is a read, and a write on this address would be a second way
    // to put a file in the cache folder.
    if (request.method != "GET" && request.method != "HEAD") {
        WebUiRouter::WriteError(out, 405, "method_not_allowed", "This address only answers GET.");
        return true;
    }
    Serve(request, out);
    return true;
}

void WebUiThumbnailRoutes::Serve(const HttpRequest& request, HttpResponse& out) {
    const std::vector<std::pair<std::string, std::string>> pairs = ParseQuery(request.query);
    const std::string* path = FindParameter(pairs, "path");
    if (path == nullptr || path->empty()) {
        WebUiRouter::WriteError(out, 400, thumbnail_api::kInvalidRequestCode,
                                "Name the recording with a \"path\" that is an absolute path.");
        return;
    }
    if (path->size() > thumbnail_api::kMaxPathBytes) {
        WebUiRouter::WriteError(out, 400, thumbnail_api::kInvalidRequestCode,
                                "That path is longer than this build can ask about.");
        return;
    }
    uint32_t width = thumbnail_api::kDefaultWidth;
    if (const std::string* text = FindParameter(pairs, "width")) {
        if (!ReadDecimal(*text, width) || width == 0 || width > thumbnail_api::kMaxBoxEdge) {
            WebUiRouter::WriteError(
                out, 400, thumbnail_api::kInvalidRequestCode,
                "The picture width must be 1 to " + std::to_string(thumbnail_api::kMaxBoxEdge) + " pixels.");
            return;
        }
    }
    uint32_t height = 0;
    if (const std::string* text = FindParameter(pairs, "height")) {
        if (!ReadDecimal(*text, height) || height > thumbnail_api::kMaxBoxEdge) {
            WebUiRouter::WriteError(
                out, 400, thumbnail_api::kInvalidRequestCode,
                "The picture height must be 0 to " + std::to_string(thumbnail_api::kMaxBoxEdge) + " pixels.");
            return;
        }
    }
    int64_t mtime = 0;
    if (const std::string* text = FindParameter(pairs, "mtime")) {
        if (!ReadMilliseconds(*text, mtime)) {
            WebUiRouter::WriteError(out, 400, thumbnail_api::kInvalidRequestCode,
                                    "\"mtime\" must be a whole number of milliseconds.");
            return;
        }
    }
    // A picture of a file the runtime is still writing shows a frame that is not the recording's, and the open that
    // builds it is the one a finished recording's rename met (the 2026-12-12 capture_stage_ file).
    if (library_detail::IsCaptureBeingWritten(runtime_, *path)) {
        library_detail::WriteInProgress(out, log_, "thumbnail", *path);
        return;
    }
    const std::string* retry = FindParameter(pairs, "retry");
    const bool look_again = retry != nullptr && *retry == "1";
    AgentFrame reply;
    if (!AskAgent(*path, width, height, mtime, look_again, reply, out))
        return;
    Picture picture;
    if (!ReadPicture(reply, picture)) {
        WebUiRouter::WriteError(out, 502, thumbnail_api::kAgentFailedCode,
                                "The desktop-user agent answered a thumbnail this build cannot read.");
        return;
    }
    if (cache_root_.empty()) {
        WebUiRouter::WriteError(out, 502, thumbnail_api::kAgentFailedCode,
                                "This session's thumbnail cache folder could not be named.");
        return;
    }
    std::string bytes;
    if (!ReadCachedPicture(picture, cache_root_, bytes, out))
        return;
    out.status = 200;
    out.SetHeader("Content-Type", picture.png ? std::string(thumbnail_api::kPngContentType)
                                              : std::string(thumbnail_api::kJpegContentType));
    out.SetHeader(thumbnail_api::kWidthHeader, std::to_string(picture.width));
    out.SetHeader(thumbnail_api::kHeightHeader, std::to_string(picture.height));
    // The picture is immutable for the file it describes. An address that carries the file's write time as its version
    // changes with the file and can be kept; one without it names a path that can be re-recorded, so it gets a short
    // window. The rest of the answer's headers are the server's own set, applied here because a response that sets its
    // cache rule is one the server leaves alone.
    const std::string* version = FindParameter(pairs, "v");
    const bool versioned = mtime != 0 && version != nullptr && *version == std::to_string(mtime);
    out.SetHeader("Cache-Control", versioned ? thumbnail_api::kVersionedCacheControl : thumbnail_api::kCacheControl);
    ApplySecurityHeaders(out, /*cache_control_no_store=*/false, /*cache_control_immutable=*/false);
    out.body = std::move(bytes);
}

bool WebUiThumbnailRoutes::AskAgent(std::string_view path, uint32_t width, uint32_t height, int64_t mtime,
                                    bool look_again, AgentFrame& reply, HttpResponse& out) {
    // Read per call and never kept (invariant 3): a link the session has dropped must not be reachable from here.
    AgentLink* agent = runtime_.Agent();
    if (agent == nullptr) {
        WebUiRouter::WriteError(out, 503, thumbnail_api::kAgentUnavailableCode,
                                "The desktop-user agent is not running, so no thumbnail can be built.");
        return false;
    }
    AgentFrame request = MakeAgentRequest(AgentOp::Thumbnail, 0);
    request.fields.push_back(static_cast<int64_t>(width));
    request.fields.push_back(static_cast<int64_t>(height));
    request.fields.push_back(mtime);
    if (look_again)
        request.fields.push_back(1);
    request.strings.emplace_back(path);
    // A picture that takes longer than one answer waits for is asked for again. Every question ends the agent's turn,
    // so whatever else the page wants comes in between, and none of them comes near the time after which the tray gives
    // the agent up.
    for (int question = 1;; ++question) {
        reply = agent->Call(request);
        const AgentRefusalCode refusal =
            reply.status == AgentStatus::Refused ? AgentRefusalCodeOf(reply) : AgentRefusalCode::None;
        if (refusal != AgentRefusalCode::StillWorking && refusal != AgentRefusalCode::NotStarted)
            break;
        if (question == thumbnail_api::kMaxQuestions) {
            WebUiRouter::WriteError(out, 503, thumbnail_api::kNotReadyCode, "The picture of this file is not ready yet.");
            return false;
        }
        // Somebody's Refresh has started the build; the questions after it only collect what it found. While no build
        // has begun it is still to be asked for: the agent would answer from memory that the file has no picture.
        if (refusal == AgentRefusalCode::StillWorking)
            request.fields.resize(3);
    }
    if (AgentStatusIsOk(static_cast<uint16_t>(reply.status)))
        return true;
    const std::string sentence =
        reply.strings.empty() ? std::string("The desktop-user agent did not say why.") : reply.strings[0];
    switch (reply.status) {
        case AgentStatus::Unavailable:
            WebUiRouter::WriteError(out, 503, thumbnail_api::kAgentUnavailableCode, sentence);
            return false;
        case AgentStatus::NotImplementedInThisBuild:
            WebUiRouter::WriteError(out, 501, thumbnail_api::kAgentNotImplementedCode, sentence);
            return false;
        case AgentStatus::Refused:
            // Every refusal this op words is about the file: it is not inside the folders the settings name, it is a
            // link, a folder, it is gone, or it has no picture. That is what a 404 says, and the sentence says which.
            WebUiRouter::WriteError(out, 404, thumbnail_api::kNotFoundCode, sentence);
            return false;
        case AgentStatus::Internal:
            // This process's own failure: a cache folder it could not create, a picture it could not write.
            WebUiRouter::WriteError(out, 502, thumbnail_api::kAgentFailedCode, sentence);
            return false;
        case AgentStatus::Ok:
            return true;
    }
    // A status outside the five this build knows is a protocol mismatch between two builds, not an answer a person can
    // act on, so it says so instead of borrowing another answer's words.
    WebUiRouter::WriteError(out, 502, thumbnail_api::kAgentFailedCode,
                            "The desktop-user agent answered a status this build does not know.");
    return false;
}

}  // namespace ce::frontend::webui
