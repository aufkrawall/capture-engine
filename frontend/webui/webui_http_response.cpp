// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/webui/webui_http.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

namespace ce::frontend::webui {
namespace {

// Copied verbatim from the plan's response-header section (invariant 5.4). No 'unsafe-inline': the UI styles
// through element.style, and its scripts and style sheets are same-origin files.
constexpr std::string_view kContentSecurityPolicy =
    "default-src 'self'; img-src 'self' data: blob:; media-src 'self' blob:; object-src 'none'; "
    "base-uri 'none'; form-action 'self'; frame-ancestors 'none'";
constexpr std::string_view kNoStore = "no-store";
constexpr std::string_view kImmutable = "max-age=31536000, immutable";

char ToLowerAscii(char character) {
    if (character >= 'A' && character <= 'Z') {
        return static_cast<char>(character - 'A' + 'a');
    }
    return character;
}

bool EqualsIgnoreCase(std::string_view left, std::string_view right) {
    if (left.size() != right.size()) {
        return false;
    }
    for (size_t index = 0; index < left.size(); ++index) {
        if (ToLowerAscii(left[index]) != ToLowerAscii(right[index])) {
            return false;
        }
    }
    return true;
}

void AppendHeader(std::string& wire, std::string_view name, std::string_view value) {
    wire.append(name.data(), name.size());
    wire.append(": ");
    wire.append(value.data(), value.size());
    wire.append("\r\n");
}

// The suffix from the last '.' of the path part, lower-cased into a small stack buffer so serving an asset
// allocates nothing. An extension that does not fit the buffer matches no entry and falls back to
// application/octet-stream.
struct Extension {
    char text[16] = {};
    size_t size = 0;
};

Extension ExtensionOf(std::string_view path) {
    Extension extension;
    const size_t cut = path.find_first_of("?#");
    if (cut != std::string_view::npos) {
        path = path.substr(0, cut);
    }
    const size_t slash = path.find_last_of('/');
    const size_t dot = path.find_last_of('.');
    if (dot == std::string_view::npos || (slash != std::string_view::npos && dot < slash)) {
        return extension;
    }
    const std::string_view suffix = path.substr(dot);
    if (suffix.size() >= sizeof(extension.text)) {
        return extension;
    }
    for (size_t index = 0; index < suffix.size(); ++index) {
        extension.text[index] = ToLowerAscii(suffix[index]);
    }
    extension.size = suffix.size();
    return extension;
}

bool ExtensionIs(const Extension& extension, std::string_view expected) {
    return std::string_view(extension.text, extension.size) == expected;
}

struct ReasonPhrase {
    int status;
    const char* phrase;
};

constexpr ReasonPhrase kReasonPhrases[] = {
    {200, "OK"},
    {201, "Created"},
    {202, "Accepted"},
    {204, "No Content"},
    {206, "Partial Content"},
    {302, "Found"},
    {304, "Not Modified"},
    {307, "Temporary Redirect"},
    {400, "Bad Request"},
    {401, "Unauthorized"},
    {403, "Forbidden"},
    {404, "Not Found"},
    {405, "Method Not Allowed"},
    {408, "Request Timeout"},
    {409, "Conflict"},
    {410, "Gone"},
    {411, "Length Required"},
    {412, "Precondition Failed"},
    {413, "Content Too Large"},
    {414, "URI Too Long"},
    {415, "Unsupported Media Type"},
    {416, "Range Not Satisfiable"},
    {422, "Unprocessable Content"},
    {429, "Too Many Requests"},
    {431, "Request Header Fields Too Large"},
    {500, "Internal Server Error"},
    {501, "Not Implemented"},
    {503, "Service Unavailable"},
    {505, "HTTP Version Not Supported"},
};

}  // namespace

void HttpResponse::SetHeader(std::string_view name, std::string_view value) {
    size_t first = headers.size();
    for (size_t index = 0; index < headers.size(); ++index) {
        if (EqualsIgnoreCase(headers[index].name, name)) {
            first = index;
            break;
        }
    }
    if (first == headers.size()) {
        headers.push_back(HttpHeader{std::string(name), std::string(value)});
        return;
    }
    headers[first].value.assign(value);
    // A caller that set the same header twice gets one line, never an ambiguous duplicate.
    for (size_t index = headers.size(); index-- > first + 1;) {
        if (EqualsIgnoreCase(headers[index].name, name)) {
            headers.erase(headers.begin() + static_cast<std::ptrdiff_t>(index));
        }
    }
}

void HttpResponse::AddHeader(std::string_view name, std::string_view value) {
    headers.push_back(HttpHeader{std::string(name), std::string(value)});
}

std::string_view HttpResponse::GetHeader(std::string_view name) const {
    for (const HttpHeader& header : headers) {
        if (EqualsIgnoreCase(header.name, name)) {
            return header.value;
        }
    }
    return {};
}

void HttpResponse::SetBody(std::string_view content_type, std::string body_bytes) {
    body = std::move(body_bytes);
    if (!content_type.empty()) {
        SetHeader("Content-Type", content_type);
    }
}

void ApplySecurityHeaders(HttpResponse& response, bool cache_control_no_store, bool cache_control_immutable) {
    response.SetHeader("Content-Security-Policy", kContentSecurityPolicy);
    response.SetHeader("X-Content-Type-Options", "nosniff");
    response.SetHeader("Referrer-Policy", "no-referrer");
    response.SetHeader("Cross-Origin-Opener-Policy", "same-origin");
    // API and auth answers are per-session and must not be cached; content-hashed assets may be cached for a
    // year. A response that is neither keeps whatever the caller set, so nothing is invented here.
    if (cache_control_no_store) {
        response.SetHeader("Cache-Control", kNoStore);
    } else if (cache_control_immutable) {
        response.SetHeader("Cache-Control", kImmutable);
    }
}

std::string SerializeHttpResponse(const HttpResponse& response) {
    std::string wire;
    wire.reserve(response.body.size() + 256);
    wire.append("HTTP/1.1 ");
    wire.append(std::to_string(response.status));
    wire.push_back(' ');
    wire.append(HttpReasonPhrase(response.status));
    wire.append("\r\n");

    bool has_content_length = false;
    bool has_connection = false;
    for (const HttpHeader& header : response.headers) {
        if (EqualsIgnoreCase(header.name, "content-length")) {
            has_content_length = true;
        } else if (EqualsIgnoreCase(header.name, "connection")) {
            has_connection = true;
        }
        AppendHeader(wire, header.name, header.value);
    }

    // 204 and 304 carry no body, and a caller that suppressed it (HEAD, an intentionally empty answer, or an
    // open event stream) must not claim one either: a `Content-Length: 0` on an event stream tells the browser
    // the response is already complete.
    const bool bounded = response.status != 204 && response.status != 304 && !response.head_only && !response.stream;
    if (bounded && !has_content_length) {
        const std::string length = std::to_string(response.body.size());
        AppendHeader(wire, "Content-Length", length);
    }
    if (response.close_after && !has_connection) {
        AppendHeader(wire, "Connection", "close");
    }
    wire.append("\r\n");
    if (bounded) {
        wire.append(response.body);
    }
    return wire;
}

const char* HttpReasonPhrase(int status) {
    for (const ReasonPhrase& entry : kReasonPhrases) {
        if (entry.status == status) {
            return entry.phrase;
        }
    }
    return "Unknown";
}

const char* ContentTypeForAsset(std::string_view path) {
    const Extension extension = ExtensionOf(path);
    if (ExtensionIs(extension, ".html")) {
        return "text/html; charset=utf-8";
    }
    if (ExtensionIs(extension, ".css")) {
        return "text/css; charset=utf-8";
    }
    if (ExtensionIs(extension, ".js")) {
        return "text/javascript; charset=utf-8";
    }
    if (ExtensionIs(extension, ".json")) {
        return "application/json; charset=utf-8";
    }
    if (ExtensionIs(extension, ".svg")) {
        return "image/svg+xml";
    }
    if (ExtensionIs(extension, ".png")) {
        return "image/png";
    }
    if (ExtensionIs(extension, ".ico")) {
        return "image/x-icon";
    }
    if (ExtensionIs(extension, ".woff2")) {
        return "font/woff2";
    }
    if (ExtensionIs(extension, ".txt")) {
        return "text/plain; charset=utf-8";
    }
    if (ExtensionIs(extension, ".mp4")) {
        return "video/mp4";
    }
    return "application/octet-stream";
}

bool IsExecutableAsset(std::string_view path) {
    const Extension extension = ExtensionOf(path);
    return ExtensionIs(extension, ".html") || ExtensionIs(extension, ".js") || ExtensionIs(extension, ".css") ||
           ExtensionIs(extension, ".svg");
}

}  // namespace ce::frontend::webui
