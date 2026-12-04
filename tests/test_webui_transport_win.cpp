// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// A smoke test of the real winsock transport (llm-wiki/webui.md, invariant 5): the server's only socket code, driven
// here over loopback so a bind, a poll, an accept, a receive and a send are exercised without a browser.
#include "frontend/webui/webui_transport.h"

#include <gtest/gtest.h>

#include <winsock2.h>

#include <ws2tcpip.h>

#include <string>
#include <vector>

namespace {

using ce::frontend::webui::kWebUiListenerSocket;
using ce::frontend::webui::MakeWinSockTransport;
using ce::frontend::webui::WebUiPollInterest;
using ce::frontend::webui::WebUiPollReady;
using ce::frontend::webui::WebUiSocket;
using ce::frontend::webui::WebUiTransport;

// The client side of the test: one blocking loopback socket, the way a browser connects.
class LoopbackClient {
public:
    explicit LoopbackClient(uint16_t port) {
        socket_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(port);
        connected_ = socket_ != INVALID_SOCKET &&
                     connect(socket_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0;
    }
    ~LoopbackClient() {
        if (socket_ != INVALID_SOCKET)
            closesocket(socket_);
    }
    bool connected() const { return connected_; }
    bool Send(const std::string& text) const {
        return send(socket_, text.data(), static_cast<int>(text.size()), 0) == static_cast<int>(text.size());
    }

private:
    SOCKET socket_ = INVALID_SOCKET;
    bool connected_ = false;
};

TEST(WebUiTransportWin, ListensPollsAcceptsAndExchangesBytes) {
    std::unique_ptr<WebUiTransport> transport = MakeWinSockTransport();
    uint16_t port = 0;
    std::string error;
    ASSERT_TRUE(transport->Listen(port, error)) << error;
    ASSERT_NE(port, 0);

    // Nothing connected yet: the poll times out and reports success, not a failure.
    WebUiPollReady ready;
    ASSERT_TRUE(transport->Poll(10, WebUiPollInterest{}, ready)) << "WSAGetLastError=" << WSAGetLastError();
    EXPECT_TRUE(ready.readable.empty());
    EXPECT_FALSE(ready.woken);

    LoopbackClient client(port);
    ASSERT_TRUE(client.connected());

    WebUiSocket accepted = -1;
    for (int attempt = 0; attempt < 200 && accepted < 0; ++attempt) {
        ASSERT_TRUE(transport->Poll(10, WebUiPollInterest{}, ready));
        for (WebUiSocket socket : ready.readable) {
            if (socket == kWebUiListenerSocket)
                accepted = transport->Accept();
        }
    }
    ASSERT_GE(accepted, 0) << "the listener never reported a pending connection";

    ASSERT_TRUE(client.Send("GET / HTTP/1.1\r\n\r\n"));
    std::string received;
    for (int attempt = 0; attempt < 200; ++attempt) {
        ASSERT_TRUE(transport->Poll(10, WebUiPollInterest{}, ready));
        for (WebUiSocket socket : ready.readable) {
            if (socket != accepted)
                continue;
            char buffer[512];
            const int got = transport->Receive(accepted, buffer, sizeof(buffer));
            if (got > 0)
                received.append(buffer, static_cast<size_t>(got));
        }
        if (!received.empty())
            break;
    }
    EXPECT_EQ(received, "GET / HTTP/1.1\r\n\r\n");
    // A socket nobody asked about for writing is never reported writable: that would make every poll return at once.
    EXPECT_TRUE(ready.writable.empty());

    const std::string reply = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n";
    EXPECT_GT(transport->Send(accepted, reply.data(), reply.size()), 0);
    transport->Close(accepted);
    transport->StopListening();
}

// Another thread's Wake() ends a wait that nothing else would end; the wait bound only turns a broken wake into a
// failure, it is not part of the expectation.
TEST(WebUiTransportWin, WakeEndsAPollThatWouldOtherwiseWait) {
    std::unique_ptr<WebUiTransport> transport = MakeWinSockTransport();
    uint16_t port = 0;
    std::string error;
    ASSERT_TRUE(transport->Listen(port, error)) << error;
    transport->Wake();
    transport->Wake();
    WebUiPollReady ready;
    ASSERT_TRUE(transport->Poll(5000, WebUiPollInterest{}, ready));
    EXPECT_TRUE(ready.woken);
    // Both wakes were drained by the one poll that saw them: the next one has nothing to report.
    ASSERT_TRUE(transport->Poll(0, WebUiPollInterest{}, ready));
    EXPECT_FALSE(ready.woken);
    transport->StopListening();
}

// The listener is only watched while the server can take a connection, and a socket with queued output is reported
// once it takes bytes.
TEST(WebUiTransportWin, ThePollWatchesOnlyWhatItIsAskedFor) {
    std::unique_ptr<WebUiTransport> transport = MakeWinSockTransport();
    uint16_t port = 0;
    std::string error;
    ASSERT_TRUE(transport->Listen(port, error)) << error;
    LoopbackClient client(port);
    ASSERT_TRUE(client.connected());

    // The connection is pending: a poll that watches the listener says so, one that does not stays quiet about it.
    WebUiPollReady ready;
    ASSERT_TRUE(transport->Poll(5000, WebUiPollInterest{}, ready));
    ASSERT_EQ(ready.readable.size(), 1u);
    ASSERT_EQ(ready.readable.front(), kWebUiListenerSocket);
    WebUiPollInterest full;
    full.accept = false;
    ASSERT_TRUE(transport->Poll(0, full, ready));
    EXPECT_TRUE(ready.readable.empty()) << "a pending connection must not be reported while every slot is taken";

    const WebUiSocket accepted = transport->Accept();
    ASSERT_GE(accepted, 0);

    WebUiPollInterest writing;
    writing.want_write.push_back(accepted);
    ASSERT_TRUE(transport->Poll(5000, writing, ready));
    ASSERT_EQ(ready.writable.size(), 1u);
    EXPECT_EQ(ready.writable.front(), accepted);
    transport->Close(accepted);
    transport->StopListening();
}

TEST(WebUiTransportWin, AnAcceptWithoutAConnectionReportsNone) {
    std::unique_ptr<WebUiTransport> transport = MakeWinSockTransport();
    uint16_t port = 0;
    std::string error;
    ASSERT_TRUE(transport->Listen(port, error)) << error;
    EXPECT_EQ(transport->Accept(), -1);
    transport->StopListening();
}

}  // namespace
