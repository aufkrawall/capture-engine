// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The poll loop over an in-memory transport (llm-wiki/webui.md, invariant 5): bootstrap handshake, request gate,
// routes, event stream and idle shutdown, all without a socket, a sleep or a runtime.
#include "frontend/webui/webui_server.h"

#include "tests/webui_fakes.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

using ce::frontend::webui::AssetBundle;
using ce::frontend::webui::MemoryPreferencesStore;
using ce::frontend::webui::RandomBytes;
using ce::frontend::webui::RecordingMode;
using ce::frontend::webui::SseEvent;
using ce::frontend::webui::WebUiPhase;
using ce::frontend::webui::WebUiServer;
using ce::frontend::webui::WebUiServerConfig;
using ce::frontend::webui::testing::FakeRuntime;
using ce::frontend::webui::testing::FakeTransport;
using ce::frontend::webui::testing::PackBundleForTest;

// A deterministic random source: enough for a secret, and comparable in an expectation.
RandomBytes FixedRandom() {
    return [](uint8_t* buffer, size_t length) {
        for (size_t index = 0; index < length; ++index)
            buffer[index] = static_cast<uint8_t>(index * 7 + 3);
        return true;
    };
}

// One server wrapped around the fakes. `port` matches the bound port the Host header must repeat.
struct Fixture {
    FakeTransport transport;
    FakeRuntime runtime;
    MemoryPreferencesStore preferences;
    AssetBundle assets;
    std::string errors;
    // Declared before the server: the server logs from its own destructor, and the sink must outlive it.
    std::vector<std::string> log;
    std::unique_ptr<WebUiServer> server;

    Fixture() {
        std::string error;
        if (!assets.Parse(PackBundleForTest({{"index.html", "<html>shell</html>"},
                                             {"js/api.1234.js", "console.log('api');"}}),
                          error)) {
            errors = error;
        }
        WebUiServerConfig config;
        config.app_version = "1.2.3";
        config.api_version = "2.2";
        server = std::make_unique<WebUiServer>(
            transport, runtime, preferences, assets, FixedRandom(),
            [this](int32_t, const std::string& line) { log.push_back(line); }, config);
        std::string start_error;
        started = server->Start(start_error);
        if (!started)
            errors += start_error;
    }

    std::string prefix() const { return "/s/" + server->session_prefix(); }
    std::string host() const { return "127.0.0.1:" + std::to_string(transport.bound_port); }

    std::string Request(const char* method, const std::string& relative, const std::string& extra_headers,
                        const std::string& body = {}) {
        return std::string(method) + " " + prefix() + relative + " HTTP/1.1\r\nHost: " + host() + "\r\n" +
               extra_headers + "Connection: close\r\n" + (body.empty() ? "" : "Content-Length: " +
                                                                              std::to_string(body.size()) + "\r\n") +
               "\r\n" + body;
    }

    std::string Cookie() const { return "Cookie: ce_sid=" + server->csrf_token() + "\r\n"; }

    bool started = false;
};

// The line terminator as a value, so a test string can stay readable.
const std::string CRLF = "\r\n";

std::string Exchange(Fixture& fixture, int64_t now_ms, const std::string& request) {
    const auto socket = fixture.transport.Connect();
    fixture.transport.Deliver(socket, request);
    fixture.server->RunOnce(now_ms, 0);
    return fixture.transport.Output(socket);
}

// The cookie value the server set on the bootstrap redirect.
std::string SessionCookie(const std::string& response) {
    const std::string marker = "Set-Cookie: ce_sid=";
    const size_t begin = response.find(marker);
    if (begin == std::string::npos)
        return {};
    const size_t value_begin = begin + marker.size();
    const size_t end = response.find(';', value_begin);
    return response.substr(value_begin, end == std::string::npos ? end : end - value_begin);
}

TEST(WebUiServer, TheBootstrapLinkRedirectsAndSetsAPathScopedCookie) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    const std::string token = fixture.server->IssueBootstrapToken(1000);
    ASSERT_FALSE(token.empty());
    const std::string response =
        Exchange(fixture, 1000, "GET " + fixture.prefix() + "/auth?token=" + token + " HTTP/1.1\r\nHost: " +
                                    fixture.host() + "\r\n\r\n");
    EXPECT_NE(response.find("302 Found"), std::string::npos) << response;
    EXPECT_NE(response.find("Location: " + fixture.prefix() + "/"), std::string::npos);
    EXPECT_NE(response.find("Path=/s/" + fixture.server->session_prefix() + "/"), std::string::npos);
    EXPECT_NE(response.find("HttpOnly"), std::string::npos);
    EXPECT_NE(response.find("SameSite=Strict"), std::string::npos);
    EXPECT_NE(response.find("Cache-Control: no-store"), std::string::npos);
    // A second use of the same link is refused, and says so.
    const std::string again = Exchange(fixture, 1001, "GET " + fixture.prefix() + "/auth?token=" + token +
                                                         " HTTP/1.1\r\nHost: " + fixture.host() + "\r\n\r\n");
    EXPECT_NE(again.find("410 Gone"), std::string::npos) << again;
    EXPECT_NE(again.find("This link has expired"), std::string::npos);
    // The page is served under the CSP that forbids inline styles, so it carries none a browser would refuse.
    EXPECT_EQ(again.find("<style"), std::string::npos) << again;
}

// The INI import may carry 2 MiB, so the server must admit a body past the default 64 KiB for that route alone - the
// parser and the connection's own buffer bound both. Revert either and a 100 KiB import is a 413 or a 431 before the
// route ever sees it; the same body on another route stays refused.
TEST(WebUiServer, TheImportPreviewTakesABodyPastTheDefaultBound) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    const std::string token = fixture.server->IssueBootstrapToken(0);
    const std::string cookie =
        SessionCookie(Exchange(fixture, 0, "GET " + fixture.prefix() + "/auth?token=" + token +
                                                " HTTP/1.1\r\nHost: " + fixture.host() + "\r\n\r\n"));
    const std::string auth = "Cookie: ce_sid=" + cookie + "\r\nX-CE-CSRF: " + fixture.server->csrf_token() + "\r\n";
    // 300 KiB: past the parser's default 64 KiB and the connection's default 192 KiB buffer, inside the import's 2 MiB.
    const std::string document =
        "{\"format\":\"ini\",\"document\":\"[General]\\n; " + std::string(300 * 1024, 'x') + "\\n\"}";
    std::string response =
        Exchange(fixture, 10, fixture.Request("POST", "/api/v1/settings/import_preview", auth, document));
    EXPECT_EQ(response.find("HTTP/1.1 413"), std::string::npos) << response.substr(0, 200);
    EXPECT_EQ(response.find("HTTP/1.1 431"), std::string::npos) << response.substr(0, 200);
    EXPECT_NE(response.find("HTTP/1.1 "), std::string::npos) << "the route answered";
    response = Exchange(fixture, 11, fixture.Request("POST", "/api/v1/settings/draft", auth, document));
    EXPECT_NE(response.find("HTTP/1.1 413"), std::string::npos) << response.substr(0, 200);
}

// The not-found page carries no inline style either.
TEST(WebUiServer, TheNotFoundPageHasNoInlineStyle) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    const std::string token = fixture.server->IssueBootstrapToken(0);
    const std::string cookie =
        SessionCookie(Exchange(fixture, 0, "GET " + fixture.prefix() + "/auth?token=" + token +
                                                " HTTP/1.1\r\nHost: " + fixture.host() + "\r\n\r\n"));
    const std::string response =
        Exchange(fixture, 10, fixture.Request("GET", "/does-not-exist", "Cookie: ce_sid=" + cookie + "\r\n"));
    EXPECT_NE(response.find("404"), std::string::npos) << response;
    EXPECT_NE(response.find("Page not found"), std::string::npos) << response;
    EXPECT_EQ(response.find("<style"), std::string::npos) << response;
}

// A rebinding page that learned the link must not trade it for a cookie on its own name, and its refused attempt
// must not use the token up: the tab the tray opened still gets in.
TEST(WebUiServer, TheBootstrapLinkChecksHostAndOriginWithoutSpendingTheToken) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    const std::string token = fixture.server->IssueBootstrapToken(1000);
    const std::string link = "GET " + fixture.prefix() + "/auth?token=" + token + " HTTP/1.1\r\n";
    std::string response = Exchange(fixture, 1000, link + "Host: rebound.example:41234\r\n\r\n");
    EXPECT_NE(response.find("403 Forbidden"), std::string::npos) << response;
    EXPECT_EQ(response.find("Set-Cookie"), std::string::npos) << response;
    response = Exchange(fixture, 1001, link + "Host: " + fixture.host() + "\r\nOrigin: https://evil.example\r\n\r\n");
    EXPECT_NE(response.find("403 Forbidden"), std::string::npos) << response;
    response = Exchange(fixture, 1002, link + "Host: " + fixture.host() + "\r\n\r\n");
    EXPECT_NE(response.find("302 Found"), std::string::npos) << response;
    EXPECT_NE(response.find("Set-Cookie: ce_sid="), std::string::npos) << response;
}

TEST(WebUiServer, AnExpiredBootstrapLinkIsGone) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    const std::string token = fixture.server->IssueBootstrapToken(0);
    const std::string response =
        Exchange(fixture, 300001, "GET " + fixture.prefix() + "/auth?token=" + token + " HTTP/1.1\r\nHost: " +
                                     fixture.host() + "\r\n\r\n");
    EXPECT_NE(response.find("410 Gone"), std::string::npos) << response;
}

TEST(WebUiServer, EveryGateRejectionIsRefusedWithoutReachingARoute) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    const std::string token = fixture.server->IssueBootstrapToken(0);
    const std::string bootstrap =
        Exchange(fixture, 0, "GET " + fixture.prefix() + "/auth?token=" + token + " HTTP/1.1\r\nHost: " +
                                 fixture.host() + "\r\n\r\n");
    const std::string cookie = SessionCookie(bootstrap);
    ASSERT_FALSE(cookie.empty());

    // No cookie at all.
    std::string response = Exchange(fixture, 10, "GET " + fixture.prefix() + "/api/v1/status HTTP/1.1\r\nHost: " +
                                                     fixture.host() + "\r\n\r\n");
    EXPECT_NE(response.find("403 Forbidden"), std::string::npos) << response;

    // A foreign Host.
    response = Exchange(fixture, 11, "GET " + fixture.prefix() + "/api/v1/status HTTP/1.1\r\nHost: localhost\r\n" +
                                         "Cookie: ce_sid=" + cookie + "\r\n\r\n");
    EXPECT_NE(response.find("403 Forbidden"), std::string::npos) << response;

    // A cross-site Origin.
    response = Exchange(fixture, 12, "GET " + fixture.prefix() + "/api/v1/status HTTP/1.1\r\nHost: " +
                                         fixture.host() + "\r\nOrigin: https://evil.example\r\nCookie: ce_sid=" +
                                         cookie + "\r\n\r\n");
    EXPECT_NE(response.find("403 Forbidden"), std::string::npos) << response;

    // A mutating request without the CSRF header.
    response = Exchange(fixture, 13, "POST " + fixture.prefix() + "/api/v1/commands/recording/stop HTTP/1.1\r\nHost: " +
                                         fixture.host() + "\r\nCookie: ce_sid=" + cookie +
                                         "\r\nContent-Length: 2\r\n\r\n{}");
    EXPECT_NE(response.find("403 Forbidden"), std::string::npos) << response;

    // The same request with the token is admitted and reaches the runtime.
    response = Exchange(fixture, 14, "POST " + fixture.prefix() + "/api/v1/commands/recording/stop HTTP/1.1\r\nHost: " +
                                         fixture.host() + "\r\nCookie: ce_sid=" + cookie +
                                         "\r\nX-CE-CSRF: " + fixture.server->csrf_token() +
                                         "\r\nContent-Length: 2\r\n\r\n{}");
    EXPECT_NE(response.find("200 OK"), std::string::npos) << response;
    EXPECT_NE(response.find("\"request\":12"), std::string::npos) << response;
}

TEST(WebUiServer, StatusSessionAndAssetsAreServed) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    fixture.runtime.status.recording_mode = 0;
    const std::string token = fixture.server->IssueBootstrapToken(0);
    const std::string cookie =
        SessionCookie(Exchange(fixture, 0, "GET " + fixture.prefix() + "/auth?token=" + token +
                                                " HTTP/1.1\r\nHost: " + fixture.host() + "\r\n\r\n"));
    const std::string auth = "Cookie: ce_sid=" + cookie + "\r\n";

    // The page itself: the index document, never cached.
    std::string response = Exchange(fixture, 20, fixture.Request("GET", "/", auth));
    EXPECT_NE(response.find("200 OK"), std::string::npos) << response;
    EXPECT_NE(response.find("<html>shell</html>"), std::string::npos);
    EXPECT_NE(response.find("Cache-Control: no-store"), std::string::npos);
    EXPECT_NE(response.find("Content-Security-Policy: default-src 'self'"), std::string::npos);

    // A content-hashed asset is immutable.
    response = Exchange(fixture, 21, fixture.Request("GET", "/js/api.1234.js", auth));
    EXPECT_NE(response.find("200 OK"), std::string::npos);
    EXPECT_NE(response.find("max-age=31536000, immutable"), std::string::npos);

    // The session document carries the CSRF token the page needs.
    response = Exchange(fixture, 22, fixture.Request("GET", "/api/v1/session", auth));
    EXPECT_NE(response.find("\"csrf\":\"" + fixture.server->csrf_token() + "\""), std::string::npos) << response;

    // Status reflects the fake runtime.
    fixture.runtime.status.recording_mode = 3;
    fixture.runtime.status.recording.mode = RecordingMode::ReplayBuffer;
    fixture.runtime.status.recording.state = ce::frontend::webui::RecordingState::Live;
    response = Exchange(fixture, 23, fixture.Request("GET", "/api/v1/status", auth));
    EXPECT_NE(response.find("\"state\":\"live\""), std::string::npos) << response;
    EXPECT_NE(response.find("\"mode\":\"replay_buffer\""), std::string::npos) << response;
    EXPECT_NE(response.find("\"streaming\":{\"available\":false}"), std::string::npos) << response;
    fixture.runtime.status.streaming_available = true;
    fixture.runtime.status.recording.mode = RecordingMode::Stream;
    response = Exchange(fixture, 23, fixture.Request("GET", "/api/v1/status", auth));
    EXPECT_NE(response.find("\"streaming\":{\"available\":true}"), std::string::npos) << response;
    EXPECT_NE(response.find("\"mode\":\"stream\""), std::string::npos) << response;
    fixture.runtime.status.recording.mode = RecordingMode::ReplayBuffer;
    EXPECT_NE(response.find("\"target\":null"), std::string::npos);
    // A reading the runtime did not report is null, not 0: a zero would show a recording that is not running.
    EXPECT_NE(response.find("\"bytes\":null"), std::string::npos) << response;
    EXPECT_NE(response.find("\"freeBytes\":null"), std::string::npos) << response;
    EXPECT_EQ(response.find("\"bytes\":0"), std::string::npos) << response;
    fixture.runtime.status.recording.bytes = 1234;
    fixture.runtime.status.output_free_bytes = 0;  // a full disk is a measured zero
    response = Exchange(fixture, 23, fixture.Request("GET", "/api/v1/status", auth));
    EXPECT_NE(response.find("\"bytes\":1234"), std::string::npos) << response;
    EXPECT_NE(response.find("\"freeBytes\":0"), std::string::npos) << response;

    // An unknown path is a 404 page, and an unsafe asset name never resolves.
    response = Exchange(fixture, 24, fixture.Request("GET", "/does-not-exist", auth));
    EXPECT_NE(response.find("404"), std::string::npos);
    response = Exchange(fixture, 25, fixture.Request("GET", "/../webui_router.cpp", auth));
    EXPECT_NE(response.find("404"), std::string::npos) << response;

    // The overlay preview is an API answer like any other: no store, and the runtime's canvas in two headers. The
    // pixels are binary, so the test looks at the head of the answer only.
    fixture.runtime.preview_image.available = true;
    fixture.runtime.preview_image.width = 2;
    fixture.runtime.preview_image.height = 1;
    fixture.runtime.preview_image.stride = 16;
    fixture.runtime.preview_image.pixels.assign(16, 7);
    response = Exchange(fixture, 25, fixture.Request("GET", "/api/v1/overlay/preview?sample=0&width=64", auth));
    EXPECT_NE(response.find("200 OK"), std::string::npos) << response;
    EXPECT_NE(response.find("Cache-Control: no-store"), std::string::npos) << "an API answer is never cached";
    EXPECT_NE(response.find("X-CE-Width: 2"), std::string::npos) << response;
    EXPECT_NE(response.find("X-CE-Height: 1"), std::string::npos) << response;
    EXPECT_NE(response.find("Content-Type: application/octet-stream"), std::string::npos) << response;
    EXPECT_NE(response.find("Content-Length: 8"), std::string::npos) << "two pixels, no padding";

    // A command without a body still reaches the runtime with its mode.
    response = Exchange(fixture, 26, "POST " + fixture.prefix() + "/api/v1/commands/recording/start HTTP/1.1\r\nHost: " +
                                         fixture.host() + "\r\n" + auth + "X-CE-CSRF: " +
                                         fixture.server->csrf_token() + "\r\nContent-Length: 16\r\n\r\n{\"mode\":\"audio\"}");
    EXPECT_NE(response.find("200 OK"), std::string::npos) << response;
    EXPECT_EQ(fixture.runtime.last_mode, RecordingMode::Audio);
}

TEST(WebUiServer, AnUnsupportedValueIsRefusedInsteadOfStored) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    const std::string token = fixture.server->IssueBootstrapToken(0);
    const std::string cookie = SessionCookie(Exchange(
        fixture, 0,
        "GET " + fixture.prefix() + "/auth?token=" + token + " HTTP/1.1" + CRLF + "Host: " + fixture.host() + CRLF + CRLF));
    const std::string body = "{\"theme\":\"neon\"}";
    const std::string response =
        Exchange(fixture, 10, "PUT " + fixture.prefix() + "/api/v1/prefs HTTP/1.1" + CRLF + "Host: " + fixture.host() +
                                  CRLF + "Cookie: ce_sid=" + cookie + CRLF + "X-CE-CSRF: " + fixture.server->csrf_token() +
                                  CRLF + "Content-Length: " + std::to_string(body.size()) + CRLF + CRLF + body);
    EXPECT_NE(response.find("400"), std::string::npos) << response;
    // The stored document keeps what it had.
    EXPECT_EQ(fixture.preferences.prefs().theme, "system");
}

TEST(WebUiServer, AnUnparsableRecordingModeIsRefusedByToggleToo) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    const std::string token = fixture.server->IssueBootstrapToken(0);
    const std::string cookie = SessionCookie(Exchange(
        fixture, 0,
        "GET " + fixture.prefix() + "/auth?token=" + token + " HTTP/1.1" + CRLF + "Host: " + fixture.host() + CRLF + CRLF));
    const std::string body = "{\"mode\":\"bogus\"}";
    const std::string response =
        Exchange(fixture, 10, "POST " + fixture.prefix() + "/api/v1/commands/recording/toggle HTTP/1.1" + CRLF + "Host: " +
                                  fixture.host() + CRLF + "Cookie: ce_sid=" + cookie + CRLF + "X-CE-CSRF: " +
                                  fixture.server->csrf_token() + CRLF + "Content-Length: " +
                                  std::to_string(body.size()) + CRLF + CRLF + body);
    EXPECT_NE(response.find("400"), std::string::npos) << response;
    EXPECT_EQ(fixture.runtime.last_mode, RecordingMode::None) << "a bogus mode must not start a video recording";
}

// The facade's reason reaches the page: a launch that needs the desktop-user agent must not read "not in this build".
TEST(WebUiServer, AnUnavailableCommandKeepsTheFacadesReason) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    fixture.runtime.launch_result = {ce::frontend::webui::CommandOutcome::Unavailable, 0,
                                     "The desktop-user agent is not running.", 0, ""};
    const std::string token = fixture.server->IssueBootstrapToken(0);
    const std::string cookie = SessionCookie(Exchange(
        fixture, 0,
        "GET " + fixture.prefix() + "/auth?token=" + token + " HTTP/1.1" + CRLF + "Host: " + fixture.host() + CRLF + CRLF));
    const std::string body = "{\"command\":\"game.exe\"}";
    const std::string response =
        Exchange(fixture, 10, "POST " + fixture.prefix() + "/api/v1/commands/target/launch HTTP/1.1" + CRLF + "Host: " +
                                  fixture.host() + CRLF + "Cookie: ce_sid=" + cookie + CRLF + "X-CE-CSRF: " +
                                  fixture.server->csrf_token() + CRLF + "Content-Length: " +
                                  std::to_string(body.size()) + CRLF + CRLF + body);
    EXPECT_NE(response.find("501"), std::string::npos) << response;
    EXPECT_NE(response.find("desktop-user agent is not running"), std::string::npos) << response;
    EXPECT_EQ(fixture.runtime.last_launch, "game.exe");
}

// EventSource only sends GET; a HEAD or POST must not become a stream that holds a slot and keeps the server awake.
TEST(WebUiServer, OnlyAGetOpensTheEventStream) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    const std::string token = fixture.server->IssueBootstrapToken(0);
    const std::string cookie = SessionCookie(Exchange(
        fixture, 0,
        "GET " + fixture.prefix() + "/auth?token=" + token + " HTTP/1.1" + CRLF + "Host: " + fixture.host() + CRLF + CRLF));
    const auto head = fixture.transport.Connect();
    fixture.transport.Deliver(head, fixture.Request("HEAD", "/events", "Cookie: ce_sid=" + cookie + CRLF));
    fixture.server->RunOnce(10, 0);
    EXPECT_NE(fixture.transport.Output(head).find("405"), std::string::npos) << fixture.transport.Output(head);
    EXPECT_FALSE(fixture.transport.IsOpen(head));
    fixture.server->RunOnce(20, 0);
    EXPECT_EQ(fixture.server->phase(), WebUiPhase::IdleCountdown) << "a refused stream is not a connected tab";
}

TEST(WebUiServer, ARuntimeThatWentAwayReportsStopped) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    const std::string token = fixture.server->IssueBootstrapToken(0);
    const std::string cookie =
        SessionCookie(Exchange(fixture, 0, "GET " + fixture.prefix() + "/auth?token=" + token +
                                                " HTTP/1.1\r\nHost: " + fixture.host() + "\r\n\r\n"));
    fixture.runtime.alive = false;
    const std::string response = Exchange(fixture, 30, fixture.Request("GET", "/api/v1/status", "Cookie: ce_sid=" + cookie + "\r\n"));
    EXPECT_NE(response.find("\"state\":\"stopped\""), std::string::npos) << response;
}

TEST(WebUiServer, TheEventStreamUpgradesAndDeliversCoalescedStatus) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    const std::string token = fixture.server->IssueBootstrapToken(0);
    const std::string cookie =
        SessionCookie(Exchange(fixture, 0, "GET " + fixture.prefix() + "/auth?token=" + token +
                                                " HTTP/1.1\r\nHost: " + fixture.host() + "\r\n\r\n"));
    const auto socket = fixture.transport.Connect();
    fixture.transport.Deliver(socket, fixture.Request("GET", "/events", "Cookie: ce_sid=" + cookie + "\r\n"));
    fixture.server->RunOnce(1000, 0);
    const std::string response = fixture.transport.Output(socket);
    // The idle rule is observed at the start of a tick, so the client counts from the next one.
    fixture.server->RunOnce(1100, 0);
    EXPECT_NE(response.find("200 OK"), std::string::npos) << response;
    EXPECT_NE(response.find("Content-Type: text/event-stream"), std::string::npos);
    EXPECT_TRUE(fixture.transport.IsOpen(socket));
    EXPECT_EQ(fixture.server->phase(), WebUiPhase::Active);
    // The first status frame arrives with the upgrade, coalesced to one per 250 ms.
    EXPECT_NE(response.find("event: status"), std::string::npos) << response;
    fixture.server->PublishEvent(SseEvent{"toast", "{\"text\":\"hi\"}"});
    fixture.server->RunOnce(1500, 0);
    const std::string after = fixture.transport.Output(socket);
    EXPECT_NE(after.find("event: toast"), std::string::npos) << after;
}

TEST(WebUiServer, AnIdleServerClosesItselfAfterAMinute) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    fixture.server->RunOnce(1000, 0);
    EXPECT_EQ(fixture.server->phase(), WebUiPhase::IdleCountdown);
    fixture.server->RunOnce(1000 + 59999, 0);
    EXPECT_TRUE(fixture.server->running());
    fixture.server->RunOnce(1000 + 60000, 0);
    EXPECT_FALSE(fixture.server->running());
    EXPECT_EQ(fixture.server->phase(), WebUiPhase::Closed);
    bool logged = false;
    for (const std::string& line : fixture.log) {
        if (line.find("[WebUI] idle shutdown") != std::string::npos)
            logged = true;
    }
    EXPECT_TRUE(logged);
}

// The status is sampled on the 250 ms grid, but a page only receives a document that differs from what it shows.
TEST(WebUiServer, AStatusSampleThatChangedNothingIsNotSent) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    const std::string token = fixture.server->IssueBootstrapToken(0);
    const std::string cookie = SessionCookie(Exchange(
        fixture, 0,
        "GET " + fixture.prefix() + "/auth?token=" + token + " HTTP/1.1" + CRLF + "Host: " + fixture.host() + CRLF + CRLF));
    const auto socket = fixture.transport.Connect();
    fixture.transport.Deliver(socket, fixture.Request("GET", "/events", "Cookie: ce_sid=" + cookie + CRLF));
    auto frames = [&] {
        const std::string output = fixture.transport.Output(socket);
        size_t count = 0;
        for (size_t at = output.find("event: status"); at != std::string::npos; at = output.find("event: status", at + 1))
            ++count;
        return count;
    };
    fixture.server->RunOnce(1000, 0);
    ASSERT_EQ(frames(), 1u);
    fixture.server->RunOnce(1250, 0);
    fixture.server->RunOnce(1500, 0);
    EXPECT_EQ(frames(), 1u) << "two samples of an idle engine reached the page";
    fixture.runtime.status.recording.state = ce::frontend::webui::RecordingState::Live;
    fixture.server->RunOnce(1750, 0);
    EXPECT_EQ(frames(), 2u);
}

// The idle timer ends the session under the lock the tray's link takes: from then on no link is issued for the
// closing listener, which is what tells the controller to start a new session instead of opening a dead page.
TEST(WebUiServer, ALinkIsRefusedOnceTheIdleTimerClosedTheSession) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    fixture.server->RunOnce(1000, 0);
    EXPECT_TRUE(fixture.server->accepting_links());
    fixture.server->RunOnce(61000, 0);
    ASSERT_FALSE(fixture.server->running());
    EXPECT_FALSE(fixture.server->accepting_links());
    EXPECT_TRUE(fixture.server->IssueBootstrapToken(61001).empty());
}

// Other threads only queue and wake: the hub, the connections and the transport stay the loop thread's own, and the
// event reaches the page on the loop's next tick.
TEST(WebUiServer, ALinkOrAnEventFromAnotherThreadOnlyQueuesAndWakesTheLoop) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    const size_t initial_wakes = fixture.transport.wakes;
    const std::string token = fixture.server->IssueBootstrapToken(0);
    EXPECT_EQ(fixture.transport.wakes, initial_wakes + 1) << "a new link cancels the idle deadline the loop sleeps on";
    const std::string cookie = SessionCookie(Exchange(
        fixture, 0,
        "GET " + fixture.prefix() + "/auth?token=" + token + " HTTP/1.1" + CRLF + "Host: " + fixture.host() + CRLF + CRLF));
    const auto socket = fixture.transport.Connect();
    fixture.transport.Deliver(socket, fixture.Request("GET", "/events", "Cookie: ce_sid=" + cookie + CRLF));
    fixture.server->RunOnce(1000, 0);
    const size_t wakes_before = fixture.transport.wakes;
    std::thread publisher([&] { fixture.server->PublishEvent(SseEvent{"toast", "{\"text\":\"saved\"}"}); });
    publisher.join();
    EXPECT_EQ(fixture.transport.wakes, wakes_before + 1);
    EXPECT_EQ(fixture.transport.Output(socket).find("event: toast"), std::string::npos)
        << "nothing is written off the loop thread";
    fixture.server->RunOnce(1100, 0);
    EXPECT_NE(fixture.transport.Output(socket).find("event: toast"), std::string::npos);
}

// A burst that outruns one tick keeps the newest events and says how many went missing.
TEST(WebUiServer, ABurstOfQueuedEventsKeepsTheNewest) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    const std::string token = fixture.server->IssueBootstrapToken(0);
    const std::string cookie = SessionCookie(Exchange(
        fixture, 0,
        "GET " + fixture.prefix() + "/auth?token=" + token + " HTTP/1.1" + CRLF + "Host: " + fixture.host() + CRLF + CRLF));
    const auto socket = fixture.transport.Connect();
    fixture.transport.Deliver(socket, fixture.Request("GET", "/events", "Cookie: ce_sid=" + cookie + CRLF));
    fixture.server->RunOnce(1000, 0);
    for (int index = 0; index < 300; ++index)
        fixture.server->PublishEvent(SseEvent{"toast", "{\"n\":" + std::to_string(index) + "}"});
    fixture.server->RunOnce(1100, 0);
    const std::string output = fixture.transport.Output(socket);
    EXPECT_EQ(output.find("{\"n\":43}"), std::string::npos) << "the 44 oldest of 300 do not fit the 256-event queue";
    EXPECT_NE(output.find("{\"n\":44}"), std::string::npos);
    EXPECT_NE(output.find("{\"n\":299}"), std::string::npos);
    bool logged = false;
    for (const std::string& line : fixture.log) {
        if (line.find("[WebUI.SSE] event queue full: 44 events dropped") != std::string::npos)
            logged = true;
    }
    EXPECT_TRUE(logged);
}

TEST(WebUiServer, APendingBootstrapTokenKeepsTheServerAlive) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    fixture.server->IssueBootstrapToken(0);
    fixture.server->RunOnce(0, 0);
    fixture.server->RunOnce(60000, 0);
    EXPECT_TRUE(fixture.server->running());
    EXPECT_EQ(fixture.server->phase(), WebUiPhase::PendingAuth);
}

TEST(WebUiServer, ARequestForAnotherSessionPrefixIsNotFound) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    const std::string response =
        Exchange(fixture, 10, "GET /s/000000000000000000000000/api/v1/status HTTP/1.1\r\nHost: " + fixture.host() +
                                  "\r\n\r\n");
    EXPECT_NE(response.find("404"), std::string::npos) << response;
}

TEST(WebUiServer, ASocketThatNeverSendsIsReclaimedByTheHeaderDeadline) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    fixture.server->IssueBootstrapToken(0);
    // Connected and silent: the poll never reports such a socket, so only the deadline can free its slot.
    const auto socket = fixture.transport.Connect();
    fixture.server->RunOnce(0, 0);
    EXPECT_TRUE(fixture.transport.IsOpen(socket));
    fixture.server->RunOnce(5000, 0);
    EXPECT_TRUE(fixture.transport.IsOpen(socket));
    fixture.server->RunOnce(10001, 0);
    EXPECT_FALSE(fixture.transport.IsOpen(socket));
    EXPECT_NE(fixture.transport.Output(socket).find("408"), std::string::npos);
}

TEST(WebUiServer, AFailedSendDropsTheConnection) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    const auto socket = fixture.transport.Connect();
    fixture.transport.failing_sockets.insert(socket);
    fixture.transport.Deliver(socket, "GET " + fixture.prefix() + "/api/v1/status HTTP/1.1" + CRLF + "Host: " +
                                          fixture.host() + CRLF + CRLF);
    fixture.server->RunOnce(10, 0);
    EXPECT_FALSE(fixture.transport.IsOpen(socket));
}

TEST(WebUiServer, ARestartedServerDoesNotKeepTheOldHubClients) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    const std::string token = fixture.server->IssueBootstrapToken(0);
    const std::string cookie = SessionCookie(Exchange(
        fixture, 0,
        "GET " + fixture.prefix() + "/auth?token=" + token + " HTTP/1.1" + CRLF + "Host: " + fixture.host() + CRLF + CRLF));
    ASSERT_FALSE(cookie.empty());
    const auto socket = fixture.transport.Connect();
    fixture.transport.Deliver(socket, fixture.Request("GET", "/events", "Cookie: ce_sid=" + cookie + CRLF));
    fixture.server->RunOnce(1000, 0);
    ASSERT_EQ(fixture.server->sse_statistics().clients_dropped, 0u);
    fixture.server->Stop();
    EXPECT_FALSE(fixture.server->running());
    // The explicit stop ends the session without waiting for the idle timer, so the phase is no longer Active.
    EXPECT_NE(fixture.server->phase(), WebUiPhase::Active);
    std::string error;
    EXPECT_TRUE(fixture.server->Start(error)) << error;
    fixture.server->RunOnce(2000, 0);
    // A fresh session has no clients, so the idle rule counts down instead of believing in the old tab.
    EXPECT_EQ(fixture.server->phase(), WebUiPhase::IdleCountdown);
}

// The loop sleeps until the next thing that is due instead of waking on a fixed period: the idle deadline, a pending
// link's expiry, a silent connection's header deadline and the 250 ms status grid each bound the wait.
TEST(WebUiServer, TheLoopSleepsUntilItsNextDeadline) {
    constexpr int kLongWait = 600000;
    {
        Fixture fixture;
        ASSERT_TRUE(fixture.started) << fixture.errors;
        fixture.server->RunOnce(1000, 0);  // the idle countdown starts here
        fixture.server->RunOnce(31000, kLongWait);
        EXPECT_EQ(fixture.transport.last_poll_timeout, 30000);
    }
    {
        Fixture fixture;
        ASSERT_TRUE(fixture.started) << fixture.errors;
        fixture.server->IssueBootstrapToken(100000);
        fixture.server->RunOnce(390000, kLongWait);
        EXPECT_EQ(fixture.transport.last_poll_timeout, 10001) << "the link stops counting at issue + 300 s + 1 ms";
    }
    {
        Fixture fixture;
        ASSERT_TRUE(fixture.started) << fixture.errors;
        fixture.server->IssueBootstrapToken(0);
        fixture.transport.Connect();
        fixture.server->RunOnce(5000, 0);  // accepted, silent
        fixture.server->RunOnce(6000, kLongWait);
        EXPECT_EQ(fixture.transport.last_poll_timeout, 9001) << "the header deadline is 10 s after the accept";
    }
    {
        Fixture fixture;
        ASSERT_TRUE(fixture.started) << fixture.errors;
        const std::string token = fixture.server->IssueBootstrapToken(0);
        const std::string cookie = SessionCookie(Exchange(
            fixture, 0,
            "GET " + fixture.prefix() + "/auth?token=" + token + " HTTP/1.1" + CRLF + "Host: " + fixture.host() + CRLF + CRLF));
        const auto socket = fixture.transport.Connect();
        fixture.transport.Deliver(socket, fixture.Request("GET", "/events", "Cookie: ce_sid=" + cookie + CRLF));
        fixture.server->RunOnce(1000, 0);
        fixture.server->RunOnce(1100, kLongWait);
        EXPECT_EQ(fixture.transport.last_poll_timeout, 150) << "the next status sample is due 250 ms after the first";
    }
}

// With every slot taken the listener is left alone: a pending connection would otherwise make every poll return at
// once while the server refuses to accept it. It is accepted as soon as a slot frees.
TEST(WebUiServer, AFullServerStopsWatchingTheListenerUntilASlotFrees) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    fixture.server->IssueBootstrapToken(0);
    for (int index = 0; index < 32; ++index)
        fixture.transport.Connect();
    fixture.server->RunOnce(0, 0);
    ASSERT_EQ(fixture.transport.open_connections(), 32u);
    const auto waiting = fixture.transport.Connect();
    fixture.server->RunOnce(1, 0);
    EXPECT_FALSE(fixture.transport.last_interest.accept);
    EXPECT_FALSE(fixture.transport.IsOpen(waiting));
    fixture.server->RunOnce(10001, 0);  // the 32 silent ones hit their header deadline and are answered with 408
    fixture.server->RunOnce(10002, 0);
    EXPECT_TRUE(fixture.transport.last_interest.accept);
    EXPECT_TRUE(fixture.transport.IsOpen(waiting));
}

// An answer that could not be written yet is watched for writability, and nothing after the request on that
// connection is parsed: a second request in the same stream is never answered behind "Connection: close".
TEST(WebUiServer, QueuedOutputIsWatchedAndALaterRequestIsNotAnswered) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    fixture.server->IssueBootstrapToken(0);
    const auto socket = fixture.transport.Connect();
    const std::string request = "GET " + fixture.prefix() + "/api/v1/status HTTP/1.1" + CRLF + "Host: " +
                                fixture.host() + CRLF + CRLF;
    fixture.transport.blocked_sockets.insert(socket);
    fixture.transport.Deliver(socket, request + request);
    fixture.server->RunOnce(10, 0);
    fixture.transport.Deliver(socket, request);
    fixture.server->RunOnce(20, 0);
    ASSERT_EQ(fixture.transport.last_interest.want_write.size(), 1u);
    EXPECT_EQ(fixture.transport.last_interest.want_write.front(), socket);
    fixture.transport.blocked_sockets.clear();
    fixture.server->RunOnce(30, 0);
    const std::string output = fixture.transport.Output(socket);
    size_t answers = 0;
    for (size_t at = output.find("HTTP/1.1 "); at != std::string::npos; at = output.find("HTTP/1.1 ", at + 1))
        ++answers;
    EXPECT_EQ(answers, 1u) << output;
    EXPECT_FALSE(fixture.transport.IsOpen(socket));
}

// A page that stops reading fills its backlog until the hub gives up on it. The socket must close with it: left open,
// a page that resumed reading got the backlog and then nothing (no status, no ping, no error), so its EventSource
// never reconnected and it showed a frozen state until the tab was reloaded.
TEST(WebUiServer, AStreamWhosePageStoppedReadingIsClosedSoThePageReconnects) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    const std::string token = fixture.server->IssueBootstrapToken(0);
    const std::string cookie = SessionCookie(Exchange(
        fixture, 0,
        "GET " + fixture.prefix() + "/auth?token=" + token + " HTTP/1.1" + CRLF + "Host: " + fixture.host() + CRLF + CRLF));
    const auto socket = fixture.transport.Connect();
    fixture.transport.Deliver(socket, fixture.Request("GET", "/events", "Cookie: ce_sid=" + cookie + CRLF));
    fixture.server->RunOnce(1000, 0);
    fixture.server->RunOnce(1050, 0);  // the idle rule counts the stream from the tick after its upgrade
    ASSERT_EQ(fixture.server->phase(), WebUiPhase::Active);
    fixture.transport.blocked_sockets.insert(socket);
    const std::string large(16 * 1024, 'x');
    for (int index = 0; index < 20; ++index)
        fixture.server->PublishEvent(SseEvent{"toast", "{\"text\":\"" + large + "\"}"});
    fixture.server->RunOnce(1100, 0);
    EXPECT_FALSE(fixture.transport.IsOpen(socket)) << "320 KiB of backlog passed the 256 KiB a stalled page may hold";
    fixture.server->RunOnce(1200, 0);
    EXPECT_EQ(fixture.server->phase(), WebUiPhase::IdleCountdown) << "the dropped page no longer counts as a tab";
    bool logged = false;
    for (const std::string& line : fixture.log) {
        if (line.find("[WebUI.SSE] dropped a client that stopped reading (0 left)") != std::string::npos)
            logged = true;
    }
    EXPECT_TRUE(logged);
}

size_t CountLines(const std::vector<std::string>& log, const std::string& text) {
    size_t count = 0;
    for (const std::string& line : log)
        count += line.find(text) != std::string::npos ? 1 : 0;
    return count;
}

// A scan that keeps hitting the gate costs one line per reason and minute, and none of its count is lost: the old rule
// (first and every 100th) never reported a burst of 99. What no line carried is reported when the session ends.
TEST(WebUiServer, RejectionsAreLoggedOncePerReasonAndMinuteAndSummedAtTheEnd) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    fixture.server->IssueBootstrapToken(0);
    const std::string foreign = "GET " + fixture.prefix() + "/api/v1/status HTTP/1.1" + CRLF +
                                "Host: rebound.example" + CRLF + CRLF;
    for (int64_t at : {1000, 1001, 1002})
        Exchange(fixture, at, foreign);
    EXPECT_EQ(CountLines(fixture.log, "[WebUI.Auth] rejected: host"), 1u);
    Exchange(fixture, 61000, foreign);
    EXPECT_EQ(CountLines(fixture.log, "[WebUI.Auth] rejected: host (4 total)"), 1u) << "a minute later it says so again";
    Exchange(fixture, 61001, foreign);
    fixture.server->Stop();
    EXPECT_EQ(CountLines(fixture.log, "[WebUI.Auth] rejected: host (5 total)"), 1u) << "the folded fifth is not lost";
}

// While a page is connected, one line a minute says what its stream carried; the rest is reported at the close.
TEST(WebUiServer, AConnectedStreamIsSummarizedOnceAMinute) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    const std::string token = fixture.server->IssueBootstrapToken(0);
    const std::string cookie = SessionCookie(Exchange(
        fixture, 0,
        "GET " + fixture.prefix() + "/auth?token=" + token + " HTTP/1.1" + CRLF + "Host: " + fixture.host() + CRLF + CRLF));
    const auto socket = fixture.transport.Connect();
    fixture.transport.Deliver(socket, fixture.Request("GET", "/events", "Cookie: ce_sid=" + cookie + CRLF));
    fixture.server->RunOnce(1000, 0);
    for (int64_t at = 1250; at <= 61000; at += 250)
        fixture.server->RunOnce(at, 0);
    EXPECT_EQ(CountLines(fixture.log, "[WebUI.SSE] last 60 s: 0 status frames, 240 unchanged samples skipped, 0 events, "
                                      "4 pings, 0 clients dropped; 1 connected"),
              1u);
    fixture.server->PublishEvent(SseEvent{"toast", "{\"text\":\"saved\"}"});
    fixture.server->RunOnce(61100, 0);
    EXPECT_EQ(CountLines(fixture.log, "[WebUI.SSE] last"), 1u) << "one line a minute, not one per tick";
    fixture.server->Stop();
    EXPECT_EQ(CountLines(fixture.log, "[WebUI.SSE] at close: 0 status frames, 0 unchanged samples skipped, 1 events"),
              1u);
}

TEST(WebUiServer, AMalformedRequestIsRejectedWithItsStatus) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    const std::string response = Exchange(fixture, 10, "NONSENSE\r\n\r\n");
    EXPECT_NE(response.find("400"), std::string::npos) << response;
}

TEST(WebUiServer, DevicesRouteReturnsEnumeratedMonitorsAudioCamerasAndEncoders) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    fixture.runtime.devices.monitors.push_back({"MON-1", "Display 1", 2560, 1440, true});
    fixture.runtime.devices.audio.push_back({"AUD-1", "Speakers", false, true});
    fixture.runtime.devices.cameras.push_back({"CAM-1", "USB Webcam", true});
    fixture.runtime.devices.encoders.push_back({"h264_nvenc", "NVENC H.264", "h264", true, true});
    const std::string token = fixture.server->IssueBootstrapToken(0);
    const std::string cookie = SessionCookie(Exchange(
        fixture, 0,
        "GET " + fixture.prefix() + "/auth?token=" + token + " HTTP/1.1" + CRLF + "Host: " + fixture.host() + CRLF + CRLF));
    const std::string response =
        Exchange(fixture, 10, fixture.Request("GET", "/api/v1/devices", "Cookie: ce_sid=" + cookie + CRLF));
    EXPECT_NE(response.find("200 OK"), std::string::npos) << response;
    EXPECT_NE(response.find("\"Display 1\""), std::string::npos) << response;
    EXPECT_NE(response.find("\"Speakers\""), std::string::npos) << response;
    EXPECT_NE(response.find("\"USB Webcam\""), std::string::npos) << response;
    EXPECT_NE(response.find("\"h264_nvenc\""), std::string::npos) << response;
    EXPECT_EQ(fixture.runtime.device_enumerations, 1);
}

}  // namespace
