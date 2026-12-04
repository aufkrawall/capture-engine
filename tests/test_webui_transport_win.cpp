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
    std::vector<WebUiSocket> readable;
    ASSERT_TRUE(transport->Poll(10, readable)) << "WSAGetLastError=" << WSAGetLastError();
    EXPECT_TRUE(readable.empty());

    LoopbackClient client(port);
    ASSERT_TRUE(client.connected());

    WebUiSocket accepted = -1;
    for (int attempt = 0; attempt < 200 && accepted < 0; ++attempt) {
        readable.clear();
        ASSERT_TRUE(transport->Poll(10, readable));
        for (WebUiSocket socket : readable) {
            if (socket == kWebUiListenerSocket)
                accepted = transport->Accept();
        }
    }
    ASSERT_GE(accepted, 0) << "the listener never reported a pending connection";

    ASSERT_TRUE(client.Send("GET / HTTP/1.1\r\n\r\n"));
    std::string received;
    for (int attempt = 0; attempt < 200; ++attempt) {
        readable.clear();
        ASSERT_TRUE(transport->Poll(10, readable));
        bool saw_peer = false;
        for (WebUiSocket socket : readable) {
            if (socket != accepted)
                continue;
            saw_peer = true;
            char buffer[512];
            const int got = transport->Receive(accepted, buffer, sizeof(buffer));
            if (got > 0)
                received.append(buffer, static_cast<size_t>(got));
        }
        if (!received.empty())
            break;
        (void)saw_peer;
    }
    EXPECT_EQ(received, "GET / HTTP/1.1\r\n\r\n");

    const std::string reply = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n";
    EXPECT_GT(transport->Send(accepted, reply.data(), reply.size()), 0);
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
