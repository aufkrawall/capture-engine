// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The socket seam of the web server.
//
// `WebUiServer` never touches Winsock: it polls this interface, so the poll loop, the connection state
// machine, the gate and the SSE plumbing run in a unit test over an in-memory fake with an injected clock
// (tests/test_webui_server.cpp). `webui_transport_win.cpp` is the only file that includes <winsock2.h> and
// is therefore compiled into the product only.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace ce::frontend::webui {

// A socket handle. -1 is "none"; the fake transport hands out small positive numbers.
using WebUiSocket = int64_t;

class WebUiTransport {
public:
    virtual ~WebUiTransport() = default;

    // Binds 127.0.0.1 with an ephemeral port and starts listening. `port` receives the bound port.
    virtual bool Listen(uint16_t& port, std::string& error) = 0;
    virtual void StopListening() = 0;

    // Waits up to `timeout_ms` for activity. `readable` receives every socket with bytes to read; the
    // listener appears in it when a connection is pending. Returns false on a fatal error (the server then
    // shuts down instead of spinning).
    virtual bool Poll(int timeout_ms, std::vector<WebUiSocket>& readable) = 0;
    // The listener is readable: returns the accepted socket, or -1 when the accept raced with a reset.
    virtual WebUiSocket Accept() = 0;

    // > 0 bytes read, 0 orderly shutdown, -1 error (treated as closed), -2 nothing available right now (the
    // caller keeps the connection and waits for the next poll).
    virtual int Receive(WebUiSocket socket, char* buffer, size_t capacity) = 0;
    // > 0 bytes written, 0 would block, -1 failed and the connection is dropped.
    virtual int Send(WebUiSocket socket, const char* data, size_t length) = 0;
    virtual void Close(WebUiSocket socket) = 0;
};

// The listener's own handle in `Poll`'s readable list. A real socket can never be this value.
constexpr WebUiSocket kWebUiListenerSocket = -1;

// The production transport (webui_transport_win.cpp, the only winsock user). Declared without winsock types so
// nothing that includes this header needs <winsock2.h>.
std::unique_ptr<WebUiTransport> MakeWinSockTransport();

}  // namespace ce::frontend::webui
