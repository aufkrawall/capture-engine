// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The socket seam of the web server.
//
// `WebUiServer` never touches Winsock: it polls this interface, so the poll loop, the connection state
// machine, the gate and the SSE plumbing run in a unit test over an in-memory fake with an injected clock
// (tests/test_webui_server.cpp). `webui_transport_win.cpp` is the only file that includes <winsock2.h>.
// Every member but Wake() belongs to the server's loop thread.

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace ce::frontend::webui {

// A socket handle. -1 is "none"; the fake transport hands out small positive numbers.
using WebUiSocket = int64_t;

// What one Poll waits for besides readable clients. The server decides it per tick, so the transport never has to
// know about connection slots or queued answers.
struct WebUiPollInterest {
    // Watch the listener. False while every connection slot is taken: a pending connection would otherwise keep the
    // poll returning at once while the server refuses to accept it, which spins the loop until a slot frees.
    bool accept = true;
    // Sockets with queued output that the last send could not finish. They are reported once they take bytes again.
    std::vector<WebUiSocket> want_write;
};

// What became ready.
struct WebUiPollReady {
    std::vector<WebUiSocket> readable;  // bytes, end of stream or an error; the listener appears as kWebUiListenerSocket
    std::vector<WebUiSocket> writable;  // only sockets named in `want_write`
    bool woken = false;                 // Wake() ended the wait
};

class WebUiTransport {
public:
    virtual ~WebUiTransport() = default;

    // Binds 127.0.0.1 with an ephemeral port and starts listening. `port` receives the bound port.
    virtual bool Listen(uint16_t& port, std::string& error) = 0;
    virtual void StopListening() = 0;

    // Waits up to `timeout_ms` for activity (0 = just look) and fills `ready`. Returns false on a fatal error (the
    // server then shuts down instead of spinning).
    virtual bool Poll(int timeout_ms, const WebUiPollInterest& interest, WebUiPollReady& ready) = 0;
    // Ends a Poll that is waiting now, or makes the next one return at once. The only member another thread may call
    // while the server's loop runs: it is how a stop, a new bootstrap token or a published event reaches a loop that
    // sleeps until its next deadline.
    virtual void Wake() = 0;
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
