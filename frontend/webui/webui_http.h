// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// HTTP/1.1 request parsing and response serialization for the loopback web UI (llm-wiki/webui.md).
//
// Scope is deliberately narrow: the only client is a browser tab on 127.0.0.1, so the parser accepts one
// request per connection, no pipelining, no `Transfer-Encoding`, no obs-fold, no absolute-form target and
// no CONNECT/TRACE. Everything outside that grammar is a rejection with the status the caller sends
// (invariant 5.3): a request the parser half-understood must never reach a route.
//
// `ParseHttpRequest` is incremental: it consumes what it can and answers NeedMore until the message is
// complete, so the server can grow its buffer without re-parsing from scratch repeatedly beyond the
// request line. Limits are values, not constants, because tests drive the exact boundary.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ce::frontend::webui {

struct HttpLimits {
    size_t request_line_bytes = 8 * 1024;
    size_t header_bytes = 16 * 1024;  // sum of all header lines, terminators included
    size_t header_lines = 64;
    size_t body_bytes = 64 * 1024;  // every route but the one below
    size_t target_bytes = 8 * 1024;
    // One exact, percent-decoded path may carry up to `large_body_bytes` instead: the server names the INI import route
    // under its session prefix (2 MiB, settings_api::kMaxImportBodyBytes). Empty means no route may.
    std::string large_body_path;
    size_t large_body_bytes = 0;
};

struct HttpHeader {
    std::string name;   // as received; lookups are case-insensitive
    std::string value;  // surrounding optional whitespace removed
};

struct HttpRequest {
    std::string method;   // upper-case as received; the gate rejects unknown ones
    std::string target;   // the raw request target, exactly as received
    std::string path;     // `target` up to '?' or '#', percent-decoded, always starting with '/'
    std::string query;    // raw text after '?', up to a '#'; ParseQuery decodes each pair exactly once
    std::string version;  // "HTTP/1.0" or "HTTP/1.1"
    std::vector<HttpHeader> headers;
    std::string body;
    bool keep_alive = true;

    // First header named `name`, case-insensitive; the empty view when absent.
    std::string_view Header(std::string_view name) const;
    // Every header named `name` in order, for the gate's duplicate checks.
    std::vector<std::string_view> Headers(std::string_view name) const;
    bool HasHeader(std::string_view name) const { return !Header(name).empty(); }
    // The request body as text, with the caller having already checked Content-Type where it matters.
    std::string_view Body() const { return body; }
};

enum class HttpParseState {
    NeedMore,  // `consumed` bytes are still needed to finish; append more input and retry
    Complete,  // `consumed` bytes form the whole request
    Rejected,  // `consumed` bytes are to be dropped; answer `status` and close
};

enum class HttpParseError {
    None,
    RequestLineMalformed,
    RequestLineTooLong,
    MethodInvalid,
    TargetInvalid,
    TargetTooLong,
    VersionUnsupported,
    HeaderMalformed,
    HeaderTooLarge,
    TooManyHeaders,
    ContentLengthInvalid,
    TransferEncodingUnsupported,
    BodyTooLarge,
    BadPercentEscape,
};

struct HttpParseOutcome {
    HttpParseState state = HttpParseState::NeedMore;
    HttpParseError error = HttpParseError::None;
    size_t consumed = 0;
    int status = 0;  // the status to answer when Rejected: 400, 405, 411, 413, 414, 431, 501, 505
};

// Parses `buffer` as the start of one request. `out` is only meaningful for Complete.
HttpParseOutcome ParseHttpRequest(std::string_view buffer, const HttpLimits& limits, HttpRequest& out);

// Percent-decoding of a path or query. `plus_is_space` applies form decoding to a query component.
bool PercentDecode(std::string_view text, std::string& out, bool plus_is_space = false);
// Percent-encodes everything outside the unreserved set, for Location and ETag-adjacent output.
std::string PercentEncodePath(std::string_view text);

struct HttpResponse {
    int status = 200;
    std::vector<HttpHeader> headers;
    std::string body;
    bool head_only = false;   // serialize headers only (HEAD, or a body the caller suppressed)
    bool close_after = false; // add `Connection: close`
    // An open-ended stream (Server-Sent Events): no Content-Length and no body, because the payload arrives
    // after the header block and the connection stays open.
    bool stream = false;

    void SetHeader(std::string_view name, std::string_view value);  // replaces an existing one
    void AddHeader(std::string_view name, std::string_view value);
    std::string_view GetHeader(std::string_view name) const;
    void SetBody(std::string_view content_type, std::string body_bytes);
};

// Adds the response headers of invariant 5.4 (CSP, nosniff, referrer policy, COOP, and no-store for API
// and auth responses). `cache_control_immutable` is for content-hashed assets.
void ApplySecurityHeaders(HttpResponse& response, bool cache_control_no_store, bool cache_control_immutable);

// The full wire form: status line, headers, blank line, body (unless head_only).
std::string SerializeHttpResponse(const HttpResponse& response);
const char* HttpReasonPhrase(int status);

// Content type by path extension, defaulting to application/octet-stream. Benchmark `.html` files are
// never `text/html` (invariant 6): the caller passes the source and gets `text/plain` for them.
const char* ContentTypeForAsset(std::string_view path);
// True for the extensions a browser can execute or style; used by the asset packer and the serving rule.
bool IsExecutableAsset(std::string_view path);

// The URL query split into decoded key/value pairs, first occurrence wins for repeated keys.
std::vector<std::pair<std::string, std::string>> ParseQuery(std::string_view query);

}  // namespace ce::frontend::webui
