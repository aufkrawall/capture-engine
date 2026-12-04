// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/webui/webui_transport.h"

#include <winsock2.h>

#include <ws2tcpip.h>

#include <windows.h>

#include <memory>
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

}  // namespace

// The only winsock user in the web UI. Non-blocking sockets, one listener on 127.0.0.1 with an ephemeral port,
// at most 64 accepted sockets (the server caps its own connections below that).
class WinSockTransport final : public WebUiTransport {
public:
    WinSockTransport() = default;
    ~WinSockTransport() override {
        StopListening();
        for (WebUiSocket socket : clients_)
            CloseSocket(socket);
        clients_.clear();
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
            CloseSocket(listener_);
            listener_ = INVALID_SOCKET;
            return false;
        }
        if (listen(listener_, SOMAXCONN) != 0) {
            error = "the loopback socket could not listen";
            CloseSocket(listener_);
            listener_ = INVALID_SOCKET;
            return false;
        }
        int length = sizeof(address);
        if (getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &length) != 0) {
            error = "the bound port could not be read";
            CloseSocket(listener_);
            listener_ = INVALID_SOCKET;
            return false;
        }
        port = ntohs(address.sin_port);
        if (!MakeNonBlocking(listener_)) {
            error = "the listener could not be made non-blocking";
            CloseSocket(listener_);
            listener_ = INVALID_SOCKET;
            return false;
        }
        return true;
    }

    void StopListening() override {
        if (listener_ != INVALID_SOCKET) {
            CloseSocket(listener_);
            listener_ = INVALID_SOCKET;
        }
    }

    bool Poll(int timeout_ms, std::vector<WebUiSocket>& readable) override {
        readable.clear();
        if (listener_ == INVALID_SOCKET)
            return false;
        std::vector<WSAPOLLFD> poll_fds;
        poll_fds.reserve(clients_.size() + 1);
        WSAPOLLFD listener_entry{};
        listener_entry.fd = listener_;
        // WSAPoll answers WSAEINVAL for an input mask it does not accept: POLLERR/POLLHUP belong in revents,
        // and a readable socket covers a peer that sent data and one that closed (recv then answers 0).
        listener_entry.events = POLLRDNORM;
        poll_fds.push_back(listener_entry);
        for (WebUiSocket socket : clients_) {
            WSAPOLLFD entry{};
            entry.fd = static_cast<SOCKET>(socket);
            entry.events = POLLRDNORM;
            poll_fds.push_back(entry);
        }
        const int ready = WSAPoll(poll_fds.data(), static_cast<ULONG>(poll_fds.size()), timeout_ms);
        if (ready == SOCKET_ERROR)
            return false;
        if (ready == 0)
            return true;
        if ((poll_fds[0].revents & POLLRDNORM) != 0)
            readable.push_back(kWebUiListenerSocket);
        for (size_t index = 1; index < poll_fds.size(); ++index) {
            if (poll_fds[index].revents != 0)
                readable.push_back(static_cast<WebUiSocket>(poll_fds[index].fd));
        }
        return true;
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
    bool winsock_started_ = false;
};

std::unique_ptr<WebUiTransport> MakeWinSockTransport() {
    return std::make_unique<WinSockTransport>();
}

}  // namespace ce::frontend::webui
