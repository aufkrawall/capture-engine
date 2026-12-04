// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The page end to end over real loopback sockets: the same request a browser sends, the handshake that sets the
// cookie, the document that comes back and the event stream that follows it (llm-wiki/webui.md, invariant 5).
// The runtime and the bundle are fakes; nothing else is.
#include "frontend/webui/webui_server.h"

#include "include/cengine/cengine.h"
#include "tests/webui_fakes.h"

#include <gtest/gtest.h>

#include <winsock2.h>

#include <ws2tcpip.h>

#include <cstdint>
#include <memory>
#include <string>

namespace {

using ce::frontend::webui::AssetBundle;
using ce::frontend::webui::MemoryPreferencesStore;
using ce::frontend::webui::RandomBytes;
using ce::frontend::webui::WebUiServer;
using ce::frontend::webui::WebUiServerConfig;
using ce::frontend::webui::testing::FakeRuntime;
using ce::frontend::webui::testing::PackBundleForTest;
using ce::frontend::webui::MakeWinSockTransport;

RandomBytes FixedRandom() {
    return [](uint8_t* buffer, size_t length) {
        for (size_t index = 0; index < length; ++index)
            buffer[index] = static_cast<uint8_t>(index * 11 + 5);
        return true;
    };
}

// A browser-shaped client: blocking connect, then non-blocking reads interleaved with the server's poll ticks,
// because the server only writes when it is driven.
class Browser {
public:
    explicit Browser(uint16_t port) {
        socket_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(port);
        connected_ = socket_ != INVALID_SOCKET &&
                     connect(socket_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0;
        u_long mode = 1;
        if (connected_)
            ioctlsocket(socket_, FIONBIO, &mode);
    }
    ~Browser() {
        if (socket_ != INVALID_SOCKET)
            closesocket(socket_);
    }
    bool connected() const { return connected_; }

    bool Send(const std::string& text) const {
        return send(socket_, text.data(), static_cast<int>(text.size()), 0) == static_cast<int>(text.size());
    }

    // Reads until the server closes the connection, driving one poll tick per round.
    std::string ReadToClose(WebUiServer& server, int64_t& now) {
        std::string text;
        for (int round = 0; round < 400; ++round) {
            now += 10;
            server.RunOnce(now, 0);
            char buffer[4096];
            for (;;) {
                const int got = recv(socket_, buffer, sizeof(buffer), 0);
                if (got > 0) {
                    text.append(buffer, static_cast<size_t>(got));
                    continue;
                }
                if (got == 0)
                    return text;  // the server closed after answering
                break;            // WSAEWOULDBLOCK
            }
        }
        return text;
    }

    // Reads what arrived so far, without waiting for a close (an event stream stays open).
    std::string ReadAvailable(WebUiServer& server, int64_t& now, int rounds = 40) {
        std::string text;
        for (int round = 0; round < rounds; ++round) {
            now += 20;
            server.RunOnce(now, 0);
            char buffer[4096];
            for (;;) {
                const int got = recv(socket_, buffer, sizeof(buffer), 0);
                if (got > 0) {
                    text.append(buffer, static_cast<size_t>(got));
                    continue;
                }
                break;
            }
        }
        return text;
    }

private:
    SOCKET socket_ = INVALID_SOCKET;
    bool connected_ = false;
};

struct PageFixture {
    std::unique_ptr<ce::frontend::webui::WebUiTransport> transport = MakeWinSockTransport();
    FakeRuntime runtime;
    MemoryPreferencesStore preferences;
    AssetBundle assets;
    std::unique_ptr<WebUiServer> server;
    int64_t now = 1000;
    std::string error;

    PageFixture() {
        std::string parse_error;
        const std::string html =
            "<!DOCTYPE html><html><head><title>CaptureEngine</title></head><body>shell</body></html>";
        if (!assets.Parse(PackBundleForTest({{"index.html", html}, {"js/api.1234.js", "console.log('api');"}}),
                          parse_error)) {
            error = parse_error;
        }
        WebUiServerConfig config;
        config.app_version = "0.1.7587";
        config.api_version = "2.2";
        server = std::make_unique<WebUiServer>(*transport, runtime, preferences, assets, FixedRandom(), nullptr, config);
        if (!server->Start(error)) {
            server.reset();
            return;
        }
        runtime.status.runtime_state = CE_RUNTIME_READY;
        runtime.status.recording.state = ce::frontend::webui::RecordingState::Live;
        runtime.status.recording.mode = ce::frontend::webui::RecordingMode::Video;
    }

    uint16_t port() const { return server->port(); }
    std::string prefix() const { return "/s/" + server->session_prefix(); }
    std::string host() const { return "127.0.0.1:" + std::to_string(port()); }
    std::string Cookie(const std::string& value) const { return "Cookie: ce_sid=" + value + "\r\n"; }
};

std::string CookieFrom(const std::string& response) {
    const std::string marker = "Set-Cookie: ce_sid=";
    const size_t begin = response.find(marker);
    if (begin == std::string::npos)
        return {};
    const size_t start = begin + marker.size();
    const size_t end = response.find(';', start);
    return response.substr(start, end == std::string::npos ? end : end - start);
}

TEST(WebUiPage, AServedDocumentComesBackOverARealSocket) {
    PageFixture fixture;
    ASSERT_TRUE(fixture.server) << fixture.error;

    // 1. The link the tray opens: the handshake answers a redirect and sets the path-scoped cookie.
    const std::string token = fixture.server->IssueBootstrapToken(fixture.now);
    Browser handshake(fixture.port());
    ASSERT_TRUE(handshake.connected());
    ASSERT_TRUE(handshake.Send("GET " + fixture.prefix() + "/auth?token=" + token + " HTTP/1.1\r\nHost: " +
                                fixture.host() + "\r\n\r\n"));
    const std::string redirect = handshake.ReadToClose(*fixture.server, fixture.now);
    ASSERT_NE(redirect.find("302 Found"), std::string::npos) << redirect;
    const std::string cookie = CookieFrom(redirect);
    ASSERT_EQ(cookie.size(), 64u) << redirect;

    // 2. Without the cookie the document is refused.
    Browser anonymous(fixture.port());
    ASSERT_TRUE(anonymous.connected());
    ASSERT_TRUE(anonymous.Send("GET " + fixture.prefix() + "/ HTTP/1.1\r\nHost: " + fixture.host() + "\r\n\r\n"));
    const std::string refused = anonymous.ReadToClose(*fixture.server, fixture.now);
    EXPECT_NE(refused.find("403 Forbidden"), std::string::npos) << refused;

    // 3. With it, the shell is served with the headers a browser needs.
    Browser page(fixture.port());
    ASSERT_TRUE(page.connected());
    ASSERT_TRUE(page.Send("GET " + fixture.prefix() + "/ HTTP/1.1\r\nHost: " + fixture.host() + "\r\n" +
                          fixture.Cookie(cookie) + "\r\n"));
    const std::string document = page.ReadToClose(*fixture.server, fixture.now);
    EXPECT_NE(document.find("200 OK"), std::string::npos) << document;
    EXPECT_NE(document.find("<!DOCTYPE html>"), std::string::npos) << document;
    EXPECT_NE(document.find("text/html; charset=utf-8"), std::string::npos);
    EXPECT_NE(document.find("Content-Security-Policy: default-src 'self'"), std::string::npos);
    EXPECT_NE(document.find("X-Content-Type-Options: nosniff"), std::string::npos);

    // 4. The session document hands the page its CSRF token, and the status route answers with the live state.
    Browser api(fixture.port());
    ASSERT_TRUE(api.connected());
    ASSERT_TRUE(api.Send("GET " + fixture.prefix() + "/api/v1/status HTTP/1.1\r\nHost: " + fixture.host() + "\r\n" +
                         fixture.Cookie(cookie) + "\r\n"));
    const std::string status = api.ReadToClose(*fixture.server, fixture.now);
    EXPECT_NE(status.find("200 OK"), std::string::npos) << status;
    EXPECT_NE(status.find("\"state\":\"ready\""), std::string::npos) << status;
    EXPECT_NE(status.find("\"state\":\"live\""), std::string::npos) << status;
}

TEST(WebUiPage, TheEventStreamStaysOpenAndCarriesStatus) {
    PageFixture fixture;
    ASSERT_TRUE(fixture.server) << fixture.error;
    const std::string token = fixture.server->IssueBootstrapToken(fixture.now);

    Browser handshake(fixture.port());
    ASSERT_TRUE(handshake.connected());
    ASSERT_TRUE(handshake.Send("GET " + fixture.prefix() + "/auth?token=" + token + " HTTP/1.1\r\nHost: " +
                                fixture.host() + "\r\n\r\n"));
    const std::string cookie = CookieFrom(handshake.ReadToClose(*fixture.server, fixture.now));
    ASSERT_FALSE(cookie.empty());

    Browser stream(fixture.port());
    ASSERT_TRUE(stream.connected());
    ASSERT_TRUE(stream.Send("GET " + fixture.prefix() + "/events HTTP/1.1\r\nHost: " + fixture.host() + "\r\n" +
                            fixture.Cookie(cookie) + "\r\n"));
    const std::string frames = stream.ReadAvailable(*fixture.server, fixture.now);
    ASSERT_NE(frames.find("200 OK"), std::string::npos) << frames;
    EXPECT_NE(frames.find("Content-Type: text/event-stream"), std::string::npos) << frames;
    // No Content-Length: a browser would treat the stream as already finished.
    EXPECT_EQ(frames.find("Content-Length"), std::string::npos) << frames;
    EXPECT_NE(frames.find("event: status"), std::string::npos) << frames;
    EXPECT_NE(frames.find("\"state\":\"ready\""), std::string::npos) << frames;
}

}  // namespace
