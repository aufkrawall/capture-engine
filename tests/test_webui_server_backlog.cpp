// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The write backlog of the poll loop (frontend/webui/webui_server.cpp): what a reader that stops reading may leave
// queued, per connection kind. The bound exists for the event stream, whose status frames would otherwise grow
// without end; an ordinary answer is finite, and a large one - a full-screen poster - must survive a send that
// would block instead of being cut off mid-transfer. Clock and transport are the fakes', so nothing sleeps.
#include "frontend/webui/webui_server.h"

#include "tests/webui_fakes.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace {

using ce::frontend::webui::AssetBundle;
using ce::frontend::webui::MemoryPreferencesStore;
using ce::frontend::webui::WebUiServer;
using ce::frontend::webui::testing::FakeRuntime;
using ce::frontend::webui::testing::FakeTransport;
using ce::frontend::webui::testing::PackBundleForTest;

// One server around the fakes, with a single asset past the 256 KiB a stalled stream may hold: the large ordinary
// answer of the test below. The random source is deterministic, as in tests/test_webui_server.cpp.
struct Fixture {
    FakeTransport transport;
    FakeRuntime runtime;
    MemoryPreferencesStore preferences;
    AssetBundle assets;
    // Declared before the server: the server logs from its own destructor, and the sink must outlive it.
    std::vector<std::string> log;
    std::unique_ptr<WebUiServer> server;

    Fixture() {
        std::string error;
        EXPECT_TRUE(assets.Parse(PackBundleForTest({{"index.html", "<html>shell</html>"},
                                                    {"img/poster.1234.png", std::string(400 * 1024, 'p')}}),
                                 error))
            << error;
        server = std::make_unique<WebUiServer>(
            transport, runtime, preferences, assets,
            [](uint8_t* buffer, size_t length) {
                for (size_t index = 0; index < length; ++index)
                    buffer[index] = static_cast<uint8_t>(index * 7 + 3);
                return true;
            },
            [this](int32_t, const std::string& line) { log.push_back(line); });
        std::string start_error;
        EXPECT_TRUE(server->Start(start_error)) << start_error;
    }

    std::string prefix() const { return "/s/" + server->session_prefix(); }
    std::string host() const { return "127.0.0.1:" + std::to_string(transport.bound_port); }
};

}  // namespace

// A large answer outlasts one write: the browser stops reading for a moment (a busy main thread), the transport
// would block, and the connection must stay open until the answer is away. Cutting a poster off mid-transfer would
// leave the page with the low-resolution tile it started from.
TEST(WebUiServerBacklog, ALargeAnswerSurvivesAPeerThatTemporarilyStopsReading) {
    Fixture fixture;
    ASSERT_TRUE(fixture.server->running());
    const std::string token = fixture.server->IssueBootstrapToken(0);
    ASSERT_FALSE(token.empty());
    // The bootstrap exchange, for the session cookie the request gate asks for.
    const auto auth = fixture.transport.Connect();
    fixture.transport.Deliver(auth, "GET " + fixture.prefix() + "/auth?token=" + token + " HTTP/1.1\r\nHost: " +
                                        fixture.host() + "\r\n\r\n");
    fixture.server->RunOnce(0, 0);
    const std::string answer = fixture.transport.Output(auth);
    const std::string marker = "Set-Cookie: ce_sid=";
    const size_t begin = answer.find(marker);
    ASSERT_NE(begin, std::string::npos) << answer;
    const size_t end = answer.find(';', begin);
    const std::string cookie = answer.substr(begin + marker.size(), end - begin - marker.size());

    const auto socket = fixture.transport.Connect();
    // The peer stops reading before the answer is written: every send would block.
    fixture.transport.blocked_sockets.insert(socket);
    fixture.transport.Deliver(socket, "GET " + fixture.prefix() + "/img/poster.1234.png HTTP/1.1\r\nHost: " +
                                          fixture.host() + "\r\nCookie: ce_sid=" + cookie + "\r\n\r\n");
    fixture.server->RunOnce(10, 0);
    // 400 KiB are pending, past the 256 KiB a stalled stream may hold: an ordinary answer is not dropped for it.
    EXPECT_TRUE(fixture.transport.IsOpen(socket)) << "a would-block send cut the answer off";
    EXPECT_EQ(fixture.transport.Output(socket).size(), 0u) << "nothing was written while the peer would block";
    fixture.transport.blocked_sockets.clear();
    fixture.server->RunOnce(20, 0);
    const std::string output = fixture.transport.Output(socket);
    EXPECT_NE(output.find("200 OK"), std::string::npos) << output.substr(0, 200);
    EXPECT_GE(output.size(), 400u * 1024u) << "the whole poster arrived once the peer read again";
    EXPECT_FALSE(fixture.transport.IsOpen(socket)) << "the answer is away, so the connection closes";
}
