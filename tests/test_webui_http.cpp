// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/webui/webui_http.h"

#include <gtest/gtest.h>

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace webui = ce::frontend::webui;

namespace {

struct ParseResult {
    webui::HttpParseOutcome outcome;
    webui::HttpRequest request;
};

ParseResult Parse(std::string_view wire, const webui::HttpLimits& limits = webui::HttpLimits{}) {
    ParseResult result;
    result.outcome = webui::ParseHttpRequest(wire, limits, result.request);
    return result;
}

// A rejection names the error, the status the caller answers, and drops the whole buffer (the connection
// closes after the answer, so nothing of the message is reused).
void ExpectRejected(std::string_view wire, webui::HttpParseError error, int status) {
    const ParseResult result = Parse(wire);
    EXPECT_EQ(result.outcome.state, webui::HttpParseState::Rejected) << "wire: " << std::string(wire);
    EXPECT_EQ(static_cast<int>(result.outcome.error), static_cast<int>(error)) << "wire: " << std::string(wire);
    EXPECT_EQ(result.outcome.status, status) << "wire: " << std::string(wire);
    EXPECT_EQ(result.outcome.consumed, wire.size());
}

webui::HttpRequest ParseComplete(std::string_view wire, const webui::HttpLimits& limits = webui::HttpLimits{}) {
    const ParseResult result = Parse(wire, limits);
    EXPECT_EQ(result.outcome.state, webui::HttpParseState::Complete) << "wire: " << std::string(wire);
    EXPECT_EQ(result.outcome.error, webui::HttpParseError::None);
    EXPECT_EQ(result.outcome.consumed, wire.size());
    return result.request;
}

// Feeds `wire` one byte at a time: every shorter prefix must be NeedMore with nothing consumed, and only the
// final byte may complete the request with the whole message consumed.
void ExpectByteByByte(const std::string& wire) {
    webui::HttpRequest request;
    for (size_t length = 1; length <= wire.size(); ++length) {
        const webui::HttpParseOutcome outcome =
            webui::ParseHttpRequest(std::string_view(wire).substr(0, length), webui::HttpLimits{}, request);
        if (length < wire.size()) {
            ASSERT_EQ(outcome.state, webui::HttpParseState::NeedMore) << "prefix of " << length << " bytes";
            ASSERT_EQ(outcome.consumed, 0u) << "prefix of " << length << " bytes";
        } else {
            ASSERT_EQ(outcome.state, webui::HttpParseState::Complete) << "prefix of " << length << " bytes";
            ASSERT_EQ(outcome.consumed, wire.size());
        }
    }
}

std::string RealisticGet() {
    return std::string("GET /s/abc123/index.html?v=2 HTTP/1.1\r\n") + "Host: 127.0.0.1:48713\r\n" +
           "User-Agent: Mozilla/5.0 (Windows NT 10.0; Win64; x64)\r\n" +
           "Accept: text/html,application/xhtml+xml\r\n" + "Cookie: ce_sid=deadbeef\r\n\r\n";
}

std::string RealisticPost() {
    return std::string("POST /s/abc123/api/v1/settings HTTP/1.1\r\n") + "Host: 127.0.0.1:48713\r\n" +
           "Content-Type: application/json\r\n" + "X-CE-CSRF: 0123456789abcdef\r\n" + "Content-Length: 7\r\n\r\n" +
           "{\"k\":1}";
}

std::string RealisticHead() {
    return std::string("HEAD /s/abc123/js/app.js HTTP/1.1\r\n") + "Host: 127.0.0.1:48713\r\n" +
           "Connection: keep-alive\r\n" + "Accept-Encoding: gzip\r\n\r\n";
}

// A request line of exactly `length` bytes: "GET " + "/aaaa..." + " HTTP/1.1" (4 + target + 9).
std::string RequestLineOfLength(size_t length) {
    return "GET /" + std::string(length - 14, 'a') + " HTTP/1.1";
}

webui::HttpLimits LimitsWith(size_t request_line_bytes, size_t header_bytes, size_t header_lines, size_t body_bytes,
                             size_t target_bytes) {
    webui::HttpLimits limits;
    limits.request_line_bytes = request_line_bytes;
    limits.header_bytes = header_bytes;
    limits.header_lines = header_lines;
    limits.body_bytes = body_bytes;
    limits.target_bytes = target_bytes;
    return limits;
}

}  // namespace

// ---- request line --------------------------------------------------------------------------------

TEST(WebUiHttpParse, ParsesMinimalGetRequest) {
    const webui::HttpRequest request = ParseComplete("GET / HTTP/1.1\r\n\r\n");
    EXPECT_EQ(request.method, "GET");
    EXPECT_EQ(request.target, "/");
    EXPECT_EQ(request.version, "HTTP/1.1");
    EXPECT_EQ(request.path, "/");
    EXPECT_EQ(request.query, "");
    EXPECT_TRUE(request.headers.empty());
    EXPECT_EQ(request.Body(), "");
    EXPECT_TRUE(request.keep_alive);
}

TEST(WebUiHttpParse, SplitsAndDecodesPathAndQuery) {
    const webui::HttpRequest request = ParseComplete("GET /a%20b/c%2Fd?q=1&r=%41 HTTP/1.1\r\n\r\n");
    EXPECT_EQ(request.target, "/a%20b/c%2Fd?q=1&r=%41");
    EXPECT_EQ(request.path, "/a b/c/d");
    // The query stays raw so an escaped '&' or '+' inside a value is not a separator; ParseQuery decodes a pair.
    EXPECT_EQ(request.query, "q=1&r=%41");
    const auto pairs = webui::ParseQuery(request.query);
    ASSERT_EQ(pairs.size(), 2u);
    EXPECT_EQ(pairs[0].first, "q");
    EXPECT_EQ(pairs[0].second, "1");
    EXPECT_EQ(pairs[1].first, "r");
    EXPECT_EQ(pairs[1].second, "A");
}

TEST(WebUiHttpParse, DropsFragmentAndKeepsEarlierQuestionMark) {
    // The fragment starts at '#' and swallows a later '?', so such a request has no query at all.
    const webui::HttpRequest request = ParseComplete("GET /page?a=1#frag?b=2 HTTP/1.1\r\n\r\n");
    EXPECT_EQ(request.path, "/page");
    EXPECT_EQ(request.query, "a=1");
    const webui::HttpRequest fragment_first = ParseComplete("GET /page#frag?b=2 HTTP/1.1\r\n\r\n");
    EXPECT_EQ(fragment_first.path, "/page");
    EXPECT_EQ(fragment_first.query, "");
}

TEST(WebUiHttpParse, ParsesPostBody) {
    const webui::HttpRequest request = ParseComplete(RealisticPost());
    EXPECT_EQ(request.method, "POST");
    EXPECT_EQ(request.Body(), "{\"k\":1}");
    EXPECT_EQ(request.Header("content-length"), "7");
}

TEST(WebUiHttpParse, TrimsHeaderValuesButKeepsInnerWhitespace) {
    const webui::HttpRequest request = ParseComplete("GET / HTTP/1.1\r\nX-A:  \t a  b \t \r\nX-B: \t\r\n\r\n");
    EXPECT_EQ(request.Header("X-A"), "a  b");
    EXPECT_EQ(request.Header("X-B"), "");
    EXPECT_EQ(request.headers.size(), 2u);
}

TEST(WebUiHttpParse, HeaderLookupIsCaseInsensitive) {
    const webui::HttpRequest request = ParseComplete("GET / HTTP/1.1\r\nHoSt: 127.0.0.1:1\r\n\r\n");
    EXPECT_EQ(request.Header("host"), "127.0.0.1:1");
    EXPECT_EQ(request.Header("HOST"), "127.0.0.1:1");
    EXPECT_TRUE(request.HasHeader("Host"));
    EXPECT_EQ(request.Header("Origin"), "");
}

TEST(WebUiHttpParse, HeadersReturnsEveryOccurrenceInOrder) {
    const webui::HttpRequest request =
        ParseComplete("GET / HTTP/1.1\r\nSet-Cookie: a=1\r\nX-Other: y\r\nset-cookie: b=2\r\n\r\n");
    const std::vector<std::string_view> cookies = request.Headers("SET-COOKIE");
    ASSERT_EQ(cookies.size(), 2u);
    EXPECT_EQ(cookies[0], "a=1");
    EXPECT_EQ(cookies[1], "b=2");
    EXPECT_EQ(request.Header("set-cookie"), "a=1");  // Header() reports the first one
}

TEST(WebUiHttpParse, ParsesHttp10Request) {
    const webui::HttpRequest request = ParseComplete("GET / HTTP/1.0\r\n\r\n");
    EXPECT_EQ(request.version, "HTTP/1.0");
}

// ---- incremental contract ------------------------------------------------------------------------

TEST(WebUiHttpParse, NeedMoreConsumesNothingAndLeavesRequestUntouched) {
    webui::HttpRequest request;
    request.method = "PREVIOUS";
    const webui::HttpParseOutcome outcome =
        webui::ParseHttpRequest("GET / HTTP/1.1\r\nHost: a\r\n", webui::HttpLimits{}, request);
    EXPECT_EQ(outcome.state, webui::HttpParseState::NeedMore);
    EXPECT_EQ(outcome.error, webui::HttpParseError::None);
    EXPECT_EQ(outcome.consumed, 0u);
    EXPECT_EQ(outcome.status, 0);
    EXPECT_EQ(request.method, "PREVIOUS");
}

TEST(WebUiHttpParse, ByteByByteGetCompletesOnlyAtTheEnd) {
    ExpectByteByByte(RealisticGet());
}

TEST(WebUiHttpParse, ByteByBytePostCompletesOnlyAtTheEnd) {
    ExpectByteByByte(RealisticPost());
}

TEST(WebUiHttpParse, ByteByByteHeadCompletesOnlyAtTheEnd) {
    ExpectByteByByte(RealisticHead());
}

TEST(WebUiHttpParse, CompleteConsumesExactlyTheMessage) {
    // A pipelined follow-up stays in the buffer for the caller to answer next.
    const std::string message = RealisticGet();
    const std::string wire = message + "GET /next HTTP/1.1\r\n\r\n";
    const ParseResult result = Parse(wire);
    ASSERT_EQ(result.outcome.state, webui::HttpParseState::Complete);
    EXPECT_EQ(result.outcome.consumed, message.size());
    EXPECT_EQ(result.request.path, "/s/abc123/index.html");
}

TEST(WebUiHttpParse, BodyNeedsEveryDeclaredByte) {
    const std::string wire = "POST /x HTTP/1.1\r\nContent-Length: 5\r\n\r\nhello";
    const std::string short_wire = wire.substr(0, wire.size() - 1);
    const ParseResult partial = Parse(short_wire);
    EXPECT_EQ(partial.outcome.state, webui::HttpParseState::NeedMore);
    EXPECT_EQ(partial.outcome.consumed, 0u);
    EXPECT_EQ(ParseComplete(wire).Body(), "hello");
}

TEST(WebUiHttpParse, BareLfTerminatesLines) {
    const webui::HttpRequest request = ParseComplete("GET /a?b=1 HTTP/1.1\nHost: a\nX-Test: v\n\n");
    EXPECT_EQ(request.Header("host"), "a");
    EXPECT_EQ(request.Header("X-Test"), "v");
}

// ---- limits --------------------------------------------------------------------------------------

TEST(WebUiHttpParse, RequestLineBytesBoundary) {
    const std::string line = RequestLineOfLength(64);
    ASSERT_EQ(line.size(), 64u);
    const webui::HttpLimits exact = LimitsWith(64, 16384, 64, 65536, 8192);
    EXPECT_EQ(Parse(line + "\r\n\r\n", exact).outcome.state, webui::HttpParseState::Complete);

    const webui::HttpLimits tight = LimitsWith(63, 16384, 64, 65536, 8192);
    const ParseResult rejected = Parse(line + "\r\n\r\n", tight);
    EXPECT_EQ(rejected.outcome.state, webui::HttpParseState::Rejected);
    EXPECT_EQ(rejected.outcome.error, webui::HttpParseError::RequestLineTooLong);
    EXPECT_EQ(rejected.outcome.status, 414);
}

TEST(WebUiHttpParse, RequestLineTooLongBeforeTerminatorArrives) {
    const ParseResult result = Parse(RequestLineOfLength(64), LimitsWith(63, 16384, 64, 65536, 8192));
    EXPECT_EQ(result.outcome.state, webui::HttpParseState::Rejected);
    EXPECT_EQ(result.outcome.error, webui::HttpParseError::RequestLineTooLong);
    EXPECT_EQ(result.outcome.status, 414);
}

TEST(WebUiHttpParse, TargetBytesBoundary) {
    const webui::HttpLimits exact = LimitsWith(8192, 16384, 64, 65536, 8);
    EXPECT_EQ(Parse("GET /1234567 HTTP/1.1\r\n\r\n", exact).outcome.state, webui::HttpParseState::Complete);

    const webui::HttpLimits tight = LimitsWith(8192, 16384, 64, 65536, 8);
    const ParseResult rejected = Parse("GET /12345678 HTTP/1.1\r\n\r\n", tight);
    EXPECT_EQ(rejected.outcome.error, webui::HttpParseError::TargetTooLong);
    EXPECT_EQ(rejected.outcome.status, 414);
}

TEST(WebUiHttpParse, HeaderBytesBoundary) {
    const std::string wire = "GET / HTTP/1.1\r\nHost: a\r\nX: b\r\n\r\n";  // 9 + 6 bytes of header lines
    const webui::HttpLimits exact = LimitsWith(8192, 15, 64, 65536, 8192);
    EXPECT_EQ(Parse(wire, exact).outcome.state, webui::HttpParseState::Complete);

    const webui::HttpLimits tight = LimitsWith(8192, 14, 64, 65536, 8192);
    const ParseResult rejected = Parse(wire, tight);
    EXPECT_EQ(rejected.outcome.error, webui::HttpParseError::HeaderTooLarge);
    EXPECT_EQ(rejected.outcome.status, 431);
}

TEST(WebUiHttpParse, HeaderLinesBoundary) {
    const std::string wire = "GET / HTTP/1.1\r\nHost: a\r\nX: b\r\n\r\n";
    const webui::HttpLimits exact = LimitsWith(8192, 16384, 2, 65536, 8192);
    EXPECT_EQ(Parse(wire, exact).outcome.state, webui::HttpParseState::Complete);

    const webui::HttpLimits tight = LimitsWith(8192, 16384, 1, 65536, 8192);
    const ParseResult rejected = Parse(wire, tight);
    EXPECT_EQ(rejected.outcome.error, webui::HttpParseError::TooManyHeaders);
    EXPECT_EQ(rejected.outcome.status, 431);
}

TEST(WebUiHttpParse, BodyBytesBoundary) {
    const webui::HttpLimits exact = LimitsWith(8192, 16384, 64, 4, 8192);
    EXPECT_EQ(Parse("POST /x HTTP/1.1\r\nContent-Length: 4\r\n\r\nabcd", exact).outcome.state,
              webui::HttpParseState::Complete);

    const webui::HttpLimits tight = LimitsWith(8192, 16384, 64, 4, 8192);
    const ParseResult rejected = Parse("POST /x HTTP/1.1\r\nContent-Length: 5\r\n\r\nabcde", tight);
    EXPECT_EQ(rejected.outcome.error, webui::HttpParseError::BodyTooLarge);
    EXPECT_EQ(rejected.outcome.status, 413);
}

// The one large-body path admits its own bound and only that path does: the INI import's 2 MiB never reaches a request
// for any other address, including a longer path that merely begins with it. Revert: one shared bound either refuses
// the import (the old 64 KiB) or admits 2 MiB everywhere.
TEST(WebUiHttpParse, TheLargeBodyPathAloneTakesTheLargerBound) {
    webui::HttpLimits limits = LimitsWith(8192, 16384, 64, 4, 8192);
    limits.large_body_path = "/s/abc/api/v1/settings/import_preview";
    limits.large_body_bytes = 8;
    const auto post = [](const std::string& path, const std::string& body) {
        return "POST " + path + " HTTP/1.1\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    };
    const std::string import = "/s/abc/api/v1/settings/import_preview";
    EXPECT_EQ(Parse(post(import, "abcdefgh"), limits).outcome.state, webui::HttpParseState::Complete);
    EXPECT_EQ(Parse(post(import, "abcdefghi"), limits).outcome.error, webui::HttpParseError::BodyTooLarge);
    EXPECT_EQ(Parse(post("/s/abc/api/v1/settings/apply", "abcdefgh"), limits).outcome.error,
              webui::HttpParseError::BodyTooLarge);
    EXPECT_EQ(Parse(post(import + "/x", "abcdefgh"), limits).outcome.error, webui::HttpParseError::BodyTooLarge);
}

// ---- request line rejections ---------------------------------------------------------------------

TEST(WebUiHttpParse, RejectsMalformedRequestLine) {
    ExpectRejected("GET  / HTTP/1.1\r\n\r\n", webui::HttpParseError::RequestLineMalformed, 400);
    ExpectRejected("GET / HTTP/1.1 \r\n\r\n", webui::HttpParseError::RequestLineMalformed, 400);
    ExpectRejected("GET /\r\n\r\n", webui::HttpParseError::RequestLineMalformed, 400);
    ExpectRejected("GET\t/ HTTP/1.1\r\n\r\n", webui::HttpParseError::RequestLineMalformed, 400);
    ExpectRejected("\r\n\r\n", webui::HttpParseError::RequestLineMalformed, 400);
}

TEST(WebUiHttpParse, RejectsLoneCarriageReturnInRequestLine) {
    ExpectRejected("GET /a\rb HTTP/1.1\r\n\r\n", webui::HttpParseError::RequestLineMalformed, 400);
}

TEST(WebUiHttpParse, RejectsUnknownMethodWith405) {
    ExpectRejected("TRACE / HTTP/1.1\r\n\r\n", webui::HttpParseError::MethodInvalid, 405);
    ExpectRejected("CONNECT 127.0.0.1:80 HTTP/1.1\r\n\r\n", webui::HttpParseError::MethodInvalid, 405);
    ExpectRejected("PATCH /x HTTP/1.1\r\n\r\n", webui::HttpParseError::MethodInvalid, 405);
}

TEST(WebUiHttpParse, MethodIsCaseSensitive) {
    ExpectRejected("get / HTTP/1.1\r\n\r\n", webui::HttpParseError::MethodInvalid, 405);
}

TEST(WebUiHttpParse, AcceptsEveryAllowedMethod) {
    for (const char* method : {"GET", "HEAD", "POST", "PUT", "DELETE", "OPTIONS"}) {
        const std::string wire = std::string(method) + " / HTTP/1.1\r\nContent-Length: 0\r\n\r\n";
        EXPECT_EQ(Parse(wire).outcome.state, webui::HttpParseState::Complete) << method;
    }
}

TEST(WebUiHttpParse, RejectsAsteriskTarget) {
    ExpectRejected("OPTIONS * HTTP/1.1\r\n\r\n", webui::HttpParseError::TargetInvalid, 400);
}

TEST(WebUiHttpParse, RejectsAbsoluteFormTarget) {
    ExpectRejected("GET http://127.0.0.1:1/x HTTP/1.1\r\n\r\n", webui::HttpParseError::TargetInvalid, 400);
}

TEST(WebUiHttpParse, RejectsBarePathTarget) {
    ExpectRejected("GET index.html HTTP/1.1\r\n\r\n", webui::HttpParseError::TargetInvalid, 400);
}

TEST(WebUiHttpParse, RejectsUnsupportedVersionWith505) {
    ExpectRejected("GET / HTTP/2.0\r\n\r\n", webui::HttpParseError::VersionUnsupported, 505);
    ExpectRejected("GET / http/1.1\r\n\r\n", webui::HttpParseError::VersionUnsupported, 505);
    ExpectRejected("GET / HTTP/1.10\r\n\r\n", webui::HttpParseError::VersionUnsupported, 505);
}

// ---- header rejections ---------------------------------------------------------------------------

TEST(WebUiHttpParse, RejectsObsFold) {
    ExpectRejected("GET / HTTP/1.1\r\nHost: a\r\n folded\r\n\r\n", webui::HttpParseError::HeaderMalformed, 400);
    ExpectRejected("GET / HTTP/1.1\r\nHost: a\r\n\tfolded\r\n\r\n", webui::HttpParseError::HeaderMalformed, 400);
}

TEST(WebUiHttpParse, RejectsWhitespaceBeforeColon) {
    ExpectRejected("GET / HTTP/1.1\r\nHost : a\r\n\r\n", webui::HttpParseError::HeaderMalformed, 400);
}

TEST(WebUiHttpParse, RejectsInvalidHeaderNameCharacter) {
    ExpectRejected("GET / HTTP/1.1\r\nHost(x): a\r\n\r\n", webui::HttpParseError::HeaderMalformed, 400);
    ExpectRejected("GET / HTTP/1.1\r\n: a\r\n\r\n", webui::HttpParseError::HeaderMalformed, 400);
}

TEST(WebUiHttpParse, RejectsControlCharacterInHeaderValue) {
    ExpectRejected("GET / HTTP/1.1\r\nX-Test: a\x01" "b\r\n\r\n", webui::HttpParseError::HeaderMalformed, 400);
}

TEST(WebUiHttpParse, RejectsLoneCarriageReturnInHeader) {
    ExpectRejected("GET / HTTP/1.1\r\nHost: a\rb\r\n\r\n", webui::HttpParseError::HeaderMalformed, 400);
}

TEST(WebUiHttpParse, RejectsHeaderWithoutColon) {
    ExpectRejected("GET / HTTP/1.1\r\nHost a\r\n\r\n", webui::HttpParseError::HeaderMalformed, 400);
}

// ---- message framing rejections ------------------------------------------------------------------

TEST(WebUiHttpParse, RejectsMalformedContentLength) {
    ExpectRejected("POST /x HTTP/1.1\r\nContent-Length: +5\r\n\r\nhello", webui::HttpParseError::ContentLengthInvalid,
                   400);
    ExpectRejected("POST /x HTTP/1.1\r\nContent-Length: -5\r\n\r\nhello", webui::HttpParseError::ContentLengthInvalid,
                   400);
    ExpectRejected("POST /x HTTP/1.1\r\nContent-Length: 1 2\r\n\r\nhello", webui::HttpParseError::ContentLengthInvalid,
                   400);
    ExpectRejected("POST /x HTTP/1.1\r\nContent-Length: \r\n\r\n", webui::HttpParseError::ContentLengthInvalid, 400);
    ExpectRejected("POST /x HTTP/1.1\r\nContent-Length: 99999999999999999999999999\r\n\r\n",
                   webui::HttpParseError::ContentLengthInvalid, 400);
}

TEST(WebUiHttpParse, RejectsDuplicateContentLength) {
    ExpectRejected("POST /x HTTP/1.1\r\nContent-Length: 3\r\nContent-Length: 3\r\n\r\nabc",
                   webui::HttpParseError::ContentLengthInvalid, 400);
    ExpectRejected("POST /x HTTP/1.1\r\nContent-Length: 3\r\nContent-Length: 4\r\n\r\nabc",
                   webui::HttpParseError::ContentLengthInvalid, 400);
}

TEST(WebUiHttpParse, RequiresContentLengthForPost) {
    ExpectRejected("POST /x HTTP/1.1\r\nHost: a\r\n\r\n", webui::HttpParseError::ContentLengthInvalid, 411);
}

TEST(WebUiHttpParse, RequiresContentLengthForPut) {
    ExpectRejected("PUT /x HTTP/1.1\r\nHost: a\r\n\r\n", webui::HttpParseError::ContentLengthInvalid, 411);
}

TEST(WebUiHttpParse, RejectsTransferEncodingWith501) {
    ExpectRejected("POST /x HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
                   webui::HttpParseError::TransferEncodingUnsupported, 501);
    ExpectRejected("GET / HTTP/1.1\r\nTransfer-Encoding: identity\r\n\r\n",
                   webui::HttpParseError::TransferEncodingUnsupported, 501);
}

TEST(WebUiHttpParse, RejectsTruncatedPercentEscape) {
    ExpectRejected("GET /a%2 HTTP/1.1\r\n\r\n", webui::HttpParseError::BadPercentEscape, 400);
    ExpectRejected("GET /a% HTTP/1.1\r\n\r\n", webui::HttpParseError::BadPercentEscape, 400);
    ExpectRejected("GET /a?b=%4 HTTP/1.1\r\n\r\n", webui::HttpParseError::BadPercentEscape, 400);
}

TEST(WebUiHttpParse, RejectsNonHexPercentEscape) {
    ExpectRejected("GET /a%zz HTTP/1.1\r\n\r\n", webui::HttpParseError::BadPercentEscape, 400);
    ExpectRejected("GET /a?b=%2G HTTP/1.1\r\n\r\n", webui::HttpParseError::BadPercentEscape, 400);
}

TEST(WebUiHttpParse, RejectsPercentEncodedNul) {
    ExpectRejected("GET /a%00b HTTP/1.1\r\n\r\n", webui::HttpParseError::TargetInvalid, 400);
    // The query is not decoded here, so its NUL is caught as an escape instead of a control byte.
    ExpectRejected("GET /a?b=%00 HTTP/1.1\r\n\r\n", webui::HttpParseError::BadPercentEscape, 400);
}

// ---- connection persistence ----------------------------------------------------------------------

TEST(WebUiHttpParse, Http10WithoutConnectionHeaderCloses) {
    EXPECT_FALSE(ParseComplete("GET / HTTP/1.0\r\n\r\n").keep_alive);
}

TEST(WebUiHttpParse, Http10KeepAliveHeaderKeepsTheConnection) {
    EXPECT_TRUE(ParseComplete("GET / HTTP/1.0\r\nConnection: keep-alive\r\n\r\n").keep_alive);
}

TEST(WebUiHttpParse, Http11CloseHeaderCloses) {
    EXPECT_FALSE(ParseComplete("GET / HTTP/1.1\r\nConnection: Close\r\n\r\n").keep_alive);
}

TEST(WebUiHttpParse, DuplicateConnectionHeadersAreAUnionAndCloseWins) {
    // RFC 9110 7.6.1: the tokens are a union, so a request that asks to close anywhere is a close; keeping only the
    // last header would report persistence the client asked to end.
    const webui::HttpRequest keep_alive_last =
        ParseComplete("GET / HTTP/1.1\r\nConnection: close\r\nConnection: keep-alive\r\n\r\n");
    EXPECT_FALSE(keep_alive_last.keep_alive);
    const webui::HttpRequest close_last =
        ParseComplete("GET / HTTP/1.1\r\nConnection: keep-alive\r\nConnection: close\r\n\r\n");
    EXPECT_FALSE(close_last.keep_alive);
    EXPECT_FALSE(ParseComplete("GET / HTTP/1.1\r\nConnection: keep-alive, close\r\n\r\n").keep_alive);
}

// ---- percent codec and query ---------------------------------------------------------------------

TEST(WebUiHttpPercent, DecodesEscapesAndPlus) {
    std::string decoded;
    EXPECT_TRUE(webui::PercentDecode("/a%20b%2Fc", decoded));
    EXPECT_EQ(decoded, "/a b/c");
    EXPECT_TRUE(webui::PercentDecode("a+b%2Bc", decoded, true));
    EXPECT_EQ(decoded, "a b+c");
    EXPECT_TRUE(webui::PercentDecode("a+b", decoded));
    EXPECT_EQ(decoded, "a+b");
}

TEST(WebUiHttpPercent, LeavesOutputUntouchedOnFailure) {
    std::string decoded = "keep";
    EXPECT_FALSE(webui::PercentDecode("bad%", decoded));
    EXPECT_EQ(decoded, "keep");
    EXPECT_FALSE(webui::PercentDecode("bad%4", decoded));
    EXPECT_EQ(decoded, "keep");
    EXPECT_FALSE(webui::PercentDecode("bad%zz", decoded));
    EXPECT_EQ(decoded, "keep");
}

TEST(WebUiHttpPercent, EncodePathEncodesEverythingOutsideTheUnreservedSet) {
    EXPECT_EQ(webui::PercentEncodePath("/a b?.txt"), "%2Fa%20b%3F.txt");
    EXPECT_EQ(webui::PercentEncodePath("Az09-._~"), "Az09-._~");
    EXPECT_EQ(webui::PercentEncodePath("%"), "%25");
}

TEST(WebUiHttpPercent, ParseQueryDecodesAndKeepsFirstOccurrence) {
    const std::vector<std::pair<std::string, std::string>> pairs =
        webui::ParseQuery("?a=1&b=two%20words&a=ignored&c&d=x+y");
    ASSERT_EQ(pairs.size(), 4u);
    EXPECT_EQ(pairs[0].first, "a");
    EXPECT_EQ(pairs[0].second, "1");
    EXPECT_EQ(pairs[1].first, "b");
    EXPECT_EQ(pairs[1].second, "two words");
    EXPECT_EQ(pairs[2].first, "c");
    EXPECT_EQ(pairs[2].second, "");
    EXPECT_EQ(pairs[3].second, "x y");
}

// ---- response ------------------------------------------------------------------------------------

TEST(WebUiHttpResponse, SetHeaderReplacesAndGetHeaderFinds) {
    webui::HttpResponse response;
    response.SetHeader("Content-Type", "text/plain");
    response.SetHeader("content-type", "text/html; charset=utf-8");
    ASSERT_EQ(response.headers.size(), 1u);
    EXPECT_EQ(response.GetHeader("CONTENT-TYPE"), "text/html; charset=utf-8");

    response.AddHeader("Set-Cookie", "a=1");
    response.AddHeader("Set-Cookie", "b=2");
    ASSERT_EQ(response.headers.size(), 3u);
    EXPECT_EQ(response.GetHeader("set-cookie"), "a=1");
    EXPECT_EQ(response.GetHeader("Missing"), "");
}

TEST(WebUiHttpResponse, SerializesGetGolden) {
    webui::HttpResponse response;
    response.SetBody("text/html; charset=utf-8", "hello");
    EXPECT_EQ(webui::SerializeHttpResponse(response),
              "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: 5\r\n\r\nhello");
}

TEST(WebUiHttpResponse, SerializesHeadOnlyWithoutBodyOrLength) {
    webui::HttpResponse response;
    response.head_only = true;
    response.SetBody("text/html; charset=utf-8", "hello");
    EXPECT_EQ(webui::SerializeHttpResponse(response),
              "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n\r\n");
}

TEST(WebUiHttpResponse, SerializesNoBodyStatusesWithoutLength) {
    webui::HttpResponse no_content;
    no_content.status = 204;
    no_content.body = "ignored";
    EXPECT_EQ(webui::SerializeHttpResponse(no_content), "HTTP/1.1 204 No Content\r\n\r\n");

    webui::HttpResponse not_modified;
    not_modified.status = 304;
    not_modified.SetHeader("ETag", "\"abc\"");
    EXPECT_EQ(webui::SerializeHttpResponse(not_modified), "HTTP/1.1 304 Not Modified\r\nETag: \"abc\"\r\n\r\n");
}

TEST(WebUiHttpResponse, SerializesCloseAfterOnce) {
    webui::HttpResponse response;
    response.close_after = true;
    response.SetBody("application/json; charset=utf-8", "{}");
    EXPECT_EQ(webui::SerializeHttpResponse(response),
              "HTTP/1.1 200 OK\r\nContent-Type: application/json; charset=utf-8\r\nContent-Length: 2\r\n"
              "Connection: close\r\n\r\n{}");

    webui::HttpResponse explicit_connection;
    explicit_connection.close_after = true;
    explicit_connection.SetHeader("Connection", "close");
    EXPECT_EQ(webui::SerializeHttpResponse(explicit_connection),
              "HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 0\r\n\r\n");
}

TEST(WebUiHttpResponse, ApplySecurityHeadersGolden) {
    webui::HttpResponse response;
    webui::ApplySecurityHeaders(response, true, false);
    const std::string expected =
        "HTTP/1.1 200 OK\r\n"
        "Content-Security-Policy: default-src 'self'; img-src 'self' data: blob:; media-src 'self' blob:; "
        "object-src 'none'; base-uri 'none'; form-action 'self'; frame-ancestors 'none'\r\n"
        "X-Content-Type-Options: nosniff\r\n"
        "Referrer-Policy: no-referrer\r\n"
        "Cross-Origin-Opener-Policy: same-origin\r\n"
        "Cache-Control: no-store\r\n"
        "Content-Length: 0\r\n\r\n";
    EXPECT_EQ(webui::SerializeHttpResponse(response), expected);
}

TEST(WebUiHttpResponse, ApplySecurityHeadersNeverDuplicatesOrInvitesCaching) {
    webui::HttpResponse immutable;
    webui::ApplySecurityHeaders(immutable, false, true);
    EXPECT_EQ(immutable.GetHeader("Cache-Control"), "max-age=31536000, immutable");

    // no-store wins when a caller asks for both; neither flag leaves the caller's value alone.
    webui::HttpResponse both;
    webui::ApplySecurityHeaders(both, true, true);
    EXPECT_EQ(both.GetHeader("Cache-Control"), "no-store");

    webui::HttpResponse untouched;
    untouched.SetHeader("Cache-Control", "public, max-age=60");
    webui::ApplySecurityHeaders(untouched, false, false);
    EXPECT_EQ(untouched.GetHeader("Cache-Control"), "public, max-age=60");
    EXPECT_EQ(untouched.headers.size(), 5u);

    // A second application must not add a second copy of anything.
    webui::ApplySecurityHeaders(untouched, false, false);
    EXPECT_EQ(untouched.headers.size(), 5u);
}

TEST(WebUiHttpResponse, ContentTypeForAssetTable) {
    struct AssetCase {
        const char* path;
        const char* type;
    };
    const AssetCase cases[] = {
        {"index.html", "text/html; charset=utf-8"},
        {"styles/app.css", "text/css; charset=utf-8"},
        {"js/api.js", "text/javascript; charset=utf-8"},
        {"layout/settings_layout.json", "application/json; charset=utf-8"},
        {"icon/captureengine_icon.svg", "image/svg+xml"},
        {"icon/icon-32.png", "image/png"},
        {"icon/favicon.ico", "image/x-icon"},
        {"fonts/inter.woff2", "font/woff2"},
        {"notes.txt", "text/plain; charset=utf-8"},
        {"clip.mp4", "video/mp4"},
        {"app.js?v=3", "text/javascript; charset=utf-8"},
        {"BENCHMARK.HTML", "text/html; charset=utf-8"},
        {"index", "application/octet-stream"},
        {"foo.tar.gz", "application/octet-stream"},
        {"dir.v2/file", "application/octet-stream"},
    };
    for (const AssetCase& item : cases) {
        EXPECT_STREQ(webui::ContentTypeForAsset(item.path), item.type) << item.path;
    }
}

TEST(WebUiHttpResponse, IsExecutableAssetTable) {
    EXPECT_TRUE(webui::IsExecutableAsset("index.html"));
    EXPECT_TRUE(webui::IsExecutableAsset("js/api.js"));
    EXPECT_TRUE(webui::IsExecutableAsset("styles/app.css"));
    EXPECT_TRUE(webui::IsExecutableAsset("icon/captureengine_icon.svg"));
    EXPECT_FALSE(webui::IsExecutableAsset("layout/settings_layout.json"));
    EXPECT_FALSE(webui::IsExecutableAsset("icon/icon-32.png"));
    EXPECT_FALSE(webui::IsExecutableAsset("fonts/inter.woff2"));
    EXPECT_FALSE(webui::IsExecutableAsset("notes.txt"));
    EXPECT_FALSE(webui::IsExecutableAsset("no-extension"));
}

TEST(WebUiHttpResponse, ReasonPhrasesCoverTheAnswerableStatuses) {
    EXPECT_STREQ(webui::HttpReasonPhrase(200), "OK");
    EXPECT_STREQ(webui::HttpReasonPhrase(405), "Method Not Allowed");
    EXPECT_STREQ(webui::HttpReasonPhrase(431), "Request Header Fields Too Large");
    EXPECT_STREQ(webui::HttpReasonPhrase(505), "HTTP Version Not Supported");
    EXPECT_STREQ(webui::HttpReasonPhrase(599), "Unknown");
}
