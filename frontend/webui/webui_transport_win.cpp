// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/webui/webui_transport.h"

#include <winsock2.h>

#include <ws2tcpip.h>

#include <windows.h>

#include <algorithm>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace ce::frontend::webui {
namespace {

constexpr size_t kMaxClientSockets = 64;

void CloseSocket(WebUiSocket socket) {
    if (socket >= 0)
        closesocket(static_cast<SOCKET>(socket));
}

bool MakeNonBlocking(SOCKET socket) {
    u_long mode = 1;
    return ioctlsocket(socket, FIONBIO, &mode) == 0;
}

int LastSocketErrorWouldBlock() {
    return WSAGetLastError() == WSAEWOULDBLOCK ? 1 : 0;
}

// A UDP socket connected to itself on loopback: the one thing WSAPoll can wait on that another thread can make
// readable with a single send. A connected datagram socket only takes datagrams from its own address, so nothing
// but this transport can wake the loop.
SOCKET OpenSelfConnectedDatagramSocket() {
    SOCKET wake = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (wake == INVALID_SOCKET)
        return INVALID_SOCKET;
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = 0;
    int length = sizeof(address);
    if (bind(wake, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 ||
        getsockname(wake, reinterpret_cast<sockaddr*>(&address), &length) != 0 ||
        connect(wake, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 || !MakeNonBlocking(wake)) {
        closesocket(wake);
        return INVALID_SOCKET;
    }
    return wake;
}

}  // namespace

// The only winsock user in the web UI. Non-blocking sockets, one listener on 127.0.0.1 with an ephemeral port,
// at most 64 accepted sockets (the server caps its own connections below that), and one wake socket.
class WinSockTransport final : public WebUiTransport {
public:
    WinSockTransport() = default;
    ~WinSockTransport() override {
        StopListening();
        for (WebUiSocket socket : clients_)
            CloseSocket(socket);
        clients_.clear();
        {
            std::lock_guard<std::mutex> lock(wake_mutex_);
            if (wake_ != INVALID_SOCKET) {
                closesocket(wake_);
                wake_ = INVALID_SOCKET;
            }
        }
        if (winsock_started_)
            WSACleanup();
    }

    bool Listen(uint16_t& port, std::string& error) override {
        if (!winsock_started_) {
            WSADATA data{};
            if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
                error = "winsock could not be initialized";
                return false;
            }
            winsock_started_ = true;
        }
        {
            std::lock_guard<std::mutex> lock(wake_mutex_);
            if (wake_ == INVALID_SOCKET)
                wake_ = OpenSelfConnectedDatagramSocket();
            if (wake_ == INVALID_SOCKET) {
                error = "the wake socket could not be created";
                return false;
            }
        }
        listener_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listener_ == INVALID_SOCKET) {
            error = "the listener socket could not be created";
            return false;
        }
        // Nothing else may share the port, and the loopback address means the page is not reachable from the
        // network even when a firewall lets it through.
        const BOOL exclusive = TRUE;
        setsockopt(listener_, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive),
                   sizeof(exclusive));
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;  // ephemeral: the bootstrap link carries whatever the system assigns
        if (bind(listener_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
            error = "the loopback port could not be bound";
            CloseSocket(static_cast<WebUiSocket>(listener_));
            listener_ = INVALID_SOCKET;
            return false;
        }
        if (listen(listener_, SOMAXCONN) != 0) {
            error = "the loopback socket could not listen";
            CloseSocket(static_cast<WebUiSocket>(listener_));
            listener_ = INVALID_SOCKET;
            return false;
        }
        int length = sizeof(address);
        if (getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &length) != 0) {
            error = "the bound port could not be read";
            CloseSocket(static_cast<WebUiSocket>(listener_));
            listener_ = INVALID_SOCKET;
            return false;
        }
        port = ntohs(address.sin_port);
        if (!MakeNonBlocking(listener_)) {
            error = "the listener could not be made non-blocking";
            CloseSocket(static_cast<WebUiSocket>(listener_));
            listener_ = INVALID_SOCKET;
            return false;
        }
        return true;
    }

    void StopListening() override {
        if (listener_ != INVALID_SOCKET) {
            CloseSocket(static_cast<WebUiSocket>(listener_));
            listener_ = INVALID_SOCKET;
        }
    }

    bool Poll(int timeout_ms, const WebUiPollInterest& interest, WebUiPollReady& ready) override {
        ready.readable.clear();
        ready.writable.clear();
        ready.woken = false;
        if (listener_ == INVALID_SOCKET)
            return false;
        SOCKET wake = INVALID_SOCKET;
        {
            std::lock_guard<std::mutex> lock(wake_mutex_);
            wake = wake_;
        }
        // WSAPoll answers WSAEINVAL for an input mask it does not accept: POLLERR/POLLHUP belong in revents,
        // and a readable socket covers a peer that sent data and one that closed (recv then answers 0).
        poll_fds_.clear();
        poll_fds_.reserve(clients_.size() + 2);
        poll_fds_.push_back(WSAPOLLFD{wake, POLLRDNORM, 0});
        const size_t listener_index = poll_fds_.size();
        if (interest.accept)
            poll_fds_.push_back(WSAPOLLFD{listener_, POLLRDNORM, 0});
        const size_t first_client = poll_fds_.size();
        for (WebUiSocket socket : clients_) {
            const bool wants_write = std::find(interest.want_write.begin(), interest.want_write.end(), socket) !=
                                     interest.want_write.end();
            // Write interest only while output is queued: an idle socket is always writable, so asking for it
            // unconditionally would make every poll return at once.
            const SHORT events = static_cast<SHORT>(POLLRDNORM | (wants_write ? POLLWRNORM : 0));
            poll_fds_.push_back(WSAPOLLFD{static_cast<SOCKET>(socket), events, 0});
        }
        const int count = WSAPoll(poll_fds_.data(), static_cast<ULONG>(poll_fds_.size()), timeout_ms);
        if (count == SOCKET_ERROR)
            return false;
        if (count == 0)
            return true;
        if (poll_fds_[0].revents != 0) {
            // Every queued wake is one reason to look again; drain them all so the next poll can sleep.
            char discard[64];
            while (recv(wake, discard, sizeof(discard), 0) > 0) {
            }
            ready.woken = true;
        }
        if (interest.accept && (poll_fds_[listener_index].revents & POLLRDNORM) != 0)
            ready.readable.push_back(kWebUiListenerSocket);
        for (size_t index = first_client; index < poll_fds_.size(); ++index) {
            const SHORT revents = poll_fds_[index].revents;
            const WebUiSocket socket = static_cast<WebUiSocket>(poll_fds_[index].fd);
            if ((revents & (POLLRDNORM | POLLHUP | POLLERR | POLLNVAL)) != 0)
                ready.readable.push_back(socket);
            if ((revents & POLLWRNORM) != 0)
                ready.writable.push_back(socket);
        }
        return true;
    }

    void Wake() override {
        std::lock_guard<std::mutex> lock(wake_mutex_);
        if (wake_ == INVALID_SOCKET)
            return;
        // A full buffer (WSAEWOULDBLOCK) means a wake is already queued, which is all a wake has to be.
        const char signal = 1;
        send(wake_, &signal, 1, 0);
    }

    WebUiSocket Accept() override {
        if (listener_ == INVALID_SOCKET)
            return -1;
        const SOCKET accepted = accept(listener_, nullptr, nullptr);
        if (accepted == INVALID_SOCKET)
            return -1;
        if (clients_.size() >= kMaxClientSockets) {
            CloseSocket(static_cast<WebUiSocket>(accepted));
            return -1;
        }
        const BOOL nodelay = TRUE;
        setsockopt(accepted, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
        if (!MakeNonBlocking(accepted)) {
            closesocket(accepted);
            return -1;
        }
        const WebUiSocket handle = static_cast<WebUiSocket>(accepted);
        clients_.push_back(handle);
        return handle;
    }

    int Receive(WebUiSocket socket, char* buffer, size_t capacity) override {
        const int received = recv(static_cast<SOCKET>(socket), buffer, static_cast<int>(capacity), 0);
        if (received == SOCKET_ERROR)
            return LastSocketErrorWouldBlock() ? -2 : -1;
        return received;
    }

    int Send(WebUiSocket socket, const char* data, size_t length) override {
        const int written = send(static_cast<SOCKET>(socket), data, static_cast<int>(length), 0);
        if (written == SOCKET_ERROR)
            return LastSocketErrorWouldBlock() ? 0 : -1;
        return written;
    }

    void Close(WebUiSocket socket) override {
        CloseSocket(socket);
        for (auto it = clients_.begin(); it != clients_.end(); ++it) {
            if (*it == socket) {
                clients_.erase(it);
                return;
            }
        }
    }

private:
    SOCKET listener_ = INVALID_SOCKET;
    std::vector<WebUiSocket> clients_;
    std::vector<WSAPOLLFD> poll_fds_;
    // Read by Wake() on any thread; created by Listen and closed by the destructor, never in between.
    std::mutex wake_mutex_;
    SOCKET wake_ = INVALID_SOCKET;
    bool winsock_started_ = false;
};

std::unique_ptr<WebUiTransport> MakeWinSockTransport() {
    return std::make_unique<WinSockTransport>();
}

}  // namespace ce::frontend::webui
