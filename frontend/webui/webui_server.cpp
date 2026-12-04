// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/webui/webui_server.h"

#include <algorithm>
#include <chrono>
#include <thread>
#include <utility>

#include <windows.h>

namespace ce::frontend::webui {
namespace {

// One read is capped so a peer cannot make the loop allocate without bound; the request parser's own limits
// reject anything that is not a request long before this.
constexpr size_t kReadChunk = 8192;
constexpr size_t kMaxBufferedBytes = 192 * 1024;
// What a client that stopped reading may leave queued before it is dropped. A status frame is well under 2 KiB
// and four go out per second, so this holds minutes of frames for a slow reader and nothing for a dead one.
constexpr size_t kMaxPendingOutBytes = 256 * 1024;

int64_t SteadyNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

}  // namespace

int64_t WebUiNowMs() {
    return SteadyNowMs();
}

namespace {

const char* kExpiredPage =
    "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\"><title>CaptureEngine</title>"
    "<style>body{font-family:system-ui,'Segoe UI Variable',sans-serif;background:#0C0E12;color:#EDF0F5;"
    "margin:0;display:grid;place-items:center;min-height:100vh}p{max-width:34rem;line-height:1.5;"
    "font-size:14px}h1{font-size:20px;font-weight:600}</style></head><body><main><h1>This link has expired"
    "</h1><p>Click the CaptureEngine tray icon to open it again.</p></main></body></html>";

const char* kMissingPage =
    "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\"><title>CaptureEngine</title>"
    "<style>body{font-family:system-ui,'Segoe UI Variable',sans-serif;background:#0C0E12;color:#EDF0F5;"
    "margin:0;display:grid;place-items:center;min-height:100vh}p{max-width:34rem;line-height:1.5;"
    "font-size:14px}h1{font-size:20px;font-weight:600}</style></head><body><main><h1>Page not found</h1>"
    "<p>Open CaptureEngine from the tray icon.</p></main></body></html>";

}  // namespace

// The thread that runs the poll loop. Defined here so <thread> stays out of the header; it must live at
// namespace scope because the header forward-declares this exact type.
class WebUiServerThread {
public:
    explicit WebUiServerThread(std::thread thread) : thread_(std::move(thread)) {}
    ~WebUiServerThread() {
        if (thread_.joinable())
            thread_.join();
    }
    void join() {
        if (thread_.joinable())
            thread_.join();
    }

private:
    std::thread thread_;
};

WebUiServer::WebUiServer(WebUiTransport& transport, RuntimeFacade& runtime, PreferencesStore& preferences,
                         const AssetBundle& assets, RandomBytes random, WebUiLogSink log, WebUiServerConfig config)
    : transport_(transport),
      config_(std::move(config)),
      random_(std::move(random)),
      log_(std::move(log)),
      assets_(assets),
      router_(runtime, assets_, preferences),
      tokens_(kMaxPendingBootstrapTokens, kBootstrapTokenTtlMs),
      idle_(config_.idle_timeout_ms) {}

WebUiServer::~WebUiServer() {
    Stop();
}

bool WebUiServer::Start(std::string& error) {
    if (running_)
        return true;
    if (!GenerateSecrets(random_, secrets_)) {
        error = "the system random generator failed";
        return false;
    }
    uint16_t port = 0;
    if (!transport_.Listen(port, error))
        return false;
    port_ = port;
    running_ = true;
    stop_requested_ = false;
    sse_ = ::ce::frontend::webui::SseHub();
    idle_ = IdleStateMachine(config_.idle_timeout_ms);
    Log(0, "[WebUI] listening on 127.0.0.1:" + std::to_string(port_));
    return true;
}

void WebUiServer::RunLoop() {
    if (!running_)
        return;
    if (thread_) {
        thread_->join();  // a finished loop thread is replaced, not reused
        thread_.reset();
    }
    stop_requested_ = false;
    thread_ = std::make_unique<WebUiServerThread>(std::thread(&WebUiServer::LoopThread, this));
}

void WebUiServer::Stop() {
    if (!running_ && !thread_)
        return;
    stop_requested_ = true;
    if (thread_) {
        thread_->join();
        thread_.reset();
    }
    for (auto& entry : connections_)
        transport_.Close(entry.first);
    connections_.clear();
    // Sockets are closed here rather than through CloseConnection, so the hub is cleared as a whole.
    sse_ = ::ce::frontend::webui::SseHub();
    transport_.StopListening();
    if (running_) {
        Log(0, "[WebUI] server stopped");
        running_ = false;
    }
}

std::string WebUiServer::IssueBootstrapToken(int64_t now_ms) {
    const std::string token = tokens_.Issue(random_, now_ms);
    if (token.empty()) {
        Log(2, "[WebUI.Auth] could not generate a bootstrap token");
        return token;
    }
    Log(0, "[WebUI.Auth] token issued");
    return token;
}

std::string WebUiServer::BootstrapUrl(std::string_view token) const {
    return BuildBootstrapUrl(port_, secrets_.session_prefix, token);
}

void WebUiServer::LoopThread() {
    // The server never competes with capture, encode or hook threads (invariant 8).
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    while (!stop_requested_) {
        RunOnce(SteadyNowMs(), 200);
        if (!running_)
            break;
    }
}

void WebUiServer::RunOnce(int64_t now_ms, int poll_timeout_ms) {
    if (!running_)
        return;
    if (started_ms_ == 0)
        started_ms_ = now_ms;
    tokens_.PruneExpired(now_ms);
    const WebUiPhase phase = idle_.Observe(IdleStateMachine::Observation{now_ms, tokens_.HasPending(now_ms),
                                                                        sse_.client_count()});
    if (phase == WebUiPhase::Closed) {
        Shutdown(now_ms);
        return;
    }
    std::vector<WebUiSocket> readable;
    if (!transport_.Poll(poll_timeout_ms, readable)) {
        Log(2, "[WebUI] the listener failed; closing the server");
        Shutdown(now_ms);
        return;
    }
    ObserveReadable(readable, now_ms);
    FlushWrites();
    sse_.Tick(now_ms);
    // A connected page gets a status frame at most four times a second, whether or not the runtime spoke: the
    // page never polls, and a quiet engine still shows a live timer.
    if (sse_.client_count() > 0 && now_ms - last_status_publish_ms_ >= SseHub::kStatusIntervalMs) {
        last_status_publish_ms_ = now_ms;
        PublishEvent(SseEvent{"status", router_.BuildStatusJson(now_ms)}, now_ms);
    }
    // A connection that never completed a request is answered and dropped, so a socket that is opened and then
    // left silent cannot hold one of the 32 slots: the poll only reports a socket with bytes, so a socket that
    // never sends one is never read and only this deadline can reclaim it.
    std::vector<WebUiSocket> expired;
    for (const auto& entry : connections_) {
        const Connection& connection = entry.second;
        if (connection.stream || connection.closing)
            continue;
        if (now_ms - connection.accepted_ms > config_.header_deadline_ms)
            expired.push_back(entry.first);
    }
    for (WebUiSocket socket : expired) {
        Connection* connection = FindConnection(socket);
        if (!connection)
            continue;
        HttpResponse response;
        WebUiRouter::WriteError(response, 408, "timeout", "The request took too long.");
        response.close_after = true;
        SendResponse(*connection, response);
        connection->closing = true;
        // Nothing more is expected on this socket, and keeping the half request would answer it again on the
        // next tick if the flush could not complete.
        connection->in.clear();
    }
    FlushWrites();
}

void WebUiServer::ObserveReadable(const std::vector<WebUiSocket>& readable, int64_t now_ms) {
    for (WebUiSocket socket : readable) {
        if (socket == kWebUiListenerSocket) {
            AcceptConnections(now_ms);
            continue;
        }
        if (Connection* connection = FindConnection(socket))
            ReadConnection(*connection, now_ms);
    }
}

void WebUiServer::AcceptConnections(int64_t now_ms) {
    for (;;) {
        if (connections_.size() >= config_.max_connections || connections_.size() >= 32)
            return;
        const WebUiSocket socket = transport_.Accept();
        if (socket < 0)
            return;
        Connection connection;
        connection.socket = socket;
        connection.accepted_ms = now_ms;
        connections_.emplace(socket, std::move(connection));
    }
}

void WebUiServer::ReadConnection(Connection& connection, int64_t now_ms) {
    char buffer[kReadChunk];
    for (;;) {
        // Parse what is already buffered before asking for more: a complete request must be answered even when
        // the peer keeps the socket open and nothing else arrives.
        if (!connection.in.empty()) {
            HttpRequest request;
            const HttpParseOutcome outcome = ParseHttpRequest(connection.in, config_.http_limits, request);
            if (outcome.state == HttpParseState::Complete) {
                connection.in.erase(0, outcome.consumed);
                Dispatch(connection, request, now_ms);
                return;
            }
            if (outcome.state == HttpParseState::Rejected) {
                HttpResponse response;
                WebUiRouter::WriteError(response, outcome.status == 0 ? 400 : outcome.status, "bad_request",
                                        "The request could not be understood.");
                response.close_after = true;
                SendResponse(connection, response);
                connection.closing = true;
                connection.in.clear();
                return;
            }
        }
        const WebUiSocket socket = connection.socket;
        const int received = transport_.Receive(socket, buffer, sizeof(buffer));
        if (received == -2)
            return;  // nothing available right now; the next poll brings more
        if (received <= 0) {
            CloseConnection(socket);
            return;
        }
        connection.in.append(buffer, static_cast<size_t>(received));
        if (connection.in.size() > kMaxBufferedBytes) {
            HttpResponse response;
            WebUiRouter::WriteError(response, 431, "request_too_large", "The request was too large.");
            response.close_after = true;
            SendResponse(connection, response);
            connection.closing = true;
            connection.in.clear();
            return;
        }
    }
}

void WebUiServer::Dispatch(Connection& connection, const HttpRequest& request, int64_t now_ms) {
    ++requests_served_;
    const std::string prefix = "/s/" + secrets_.session_prefix;
    if (request.path.rfind(prefix, 0) != 0) {
        // Nothing outside the session path exists, not even a hint that a server is here.
        HttpResponse response;
        WebUiRouter::WriteError(response, 404, "not_found", "This address does not exist.");
        response.close_after = true;
        SendResponse(connection, response);
        connection.closing = true;
        return;
    }
    std::string_view rest = std::string_view(request.path).substr(prefix.size());
    // The query is already split off the path, so this is the whole bootstrap route; an escaped "%3F" is a path byte.
    if (rest == "/auth") {
        HandleBootstrap(connection, request, now_ms);
        return;
    }
    HandleGated(connection, request, now_ms);
}

void WebUiServer::HandleBootstrap(Connection& connection, const HttpRequest& request, int64_t now_ms) {
    if (request.method != "GET") {
        HttpResponse response;
        WebUiRouter::WriteError(response, 405, "method_not_allowed", "This address only answers GET.");
        response.close_after = true;
        SendResponse(connection, response);
        connection.closing = true;
        return;
    }
    // The link carries no cookie yet, but it is still a request to this exact origin (invariant 5.2): a page that
    // rebinds its own name to 127.0.0.1 must not trade a leaked link for a cookie scoped to that name. A refused
    // request leaves the token unused, so the tab the tray opened still gets in.
    const GateRejection rejection = CheckGate(request, /*require_cookie=*/false);
    if (rejection != GateRejection::None) {
        RefuseByGate(connection, rejection);
        return;
    }
    std::string token;
    for (const auto& pair : ParseQuery(request.query)) {
        if (pair.first == "token") {
            token = pair.second;
            break;
        }
    }
    const BootstrapTokens::ConsumeResult result = tokens_.Consume(token, now_ms);
    HttpResponse response;
    if (result == BootstrapTokens::ConsumeResult::Accepted) {
        Log(0, "[WebUI.Auth] token consumed");
        response.status = 302;
        response.SetHeader("Location", "/s/" + secrets_.session_prefix + "/");
        response.SetHeader("Set-Cookie",
                           BuildSessionCookie("ce_sid", secrets_.cookie_value, secrets_.session_prefix));
        ApplySecurityHeaders(response, true, false);
        response.close_after = true;
    } else {
        switch (result) {
            case BootstrapTokens::ConsumeResult::Expired:
                Log(0, "[WebUI.Auth] token expired");
                break;
            case BootstrapTokens::ConsumeResult::NotYetValid:
                Log(1, "[WebUI.Auth] token used before it was issued");
                break;
            case BootstrapTokens::ConsumeResult::Unknown:
            case BootstrapTokens::ConsumeResult::Accepted:
                LogRejection("token");
                break;
        }
        response.status = 410;
        response.SetHeader("Content-Type", "text/html; charset=utf-8");
        ApplySecurityHeaders(response, true, false);
        response.SetBody("text/html; charset=utf-8", kExpiredPage);
        response.close_after = true;
    }
    SendResponse(connection, response);
    connection.closing = true;
}

GateRejection WebUiServer::CheckGate(const HttpRequest& request, bool require_cookie) const {
    if (request.Headers("Host").size() > 1 || request.Headers("Origin").size() > 1 ||
        request.Headers("X-CE-CSRF").size() > 1) {
        return GateRejection::Duplicate;
    }
    GateConfig gate;
    gate.expected_host = "127.0.0.1:" + std::to_string(port_);
    gate.expected_origin = "http://" + gate.expected_host;
    gate.cookie_name = "ce_sid";
    gate.cookie_value = secrets_.cookie_value;
    gate.csrf_token = secrets_.csrf_token;
    gate.require_csrf = config_.require_csrf;
    gate.require_cookie = require_cookie;
    GateInput input;
    input.method = request.method;
    input.host = request.Header("Host");
    input.origin = request.Header("Origin");
    input.cookie = request.Header("Cookie");
    input.csrf = request.Header("X-CE-CSRF");
    return EvaluateRequestGate(input, gate);
}

void WebUiServer::RefuseByGate(Connection& connection, GateRejection rejection) {
    LogRejection(GateRejectionName(rejection));
    HttpResponse response;
    WebUiRouter::WriteError(response, rejection == GateRejection::Method ? 405 : 403, "forbidden",
                            "CaptureEngine refused this request.");
    response.close_after = true;
    SendResponse(connection, response);
    connection.closing = true;
}

void WebUiServer::HandleGated(Connection& connection, const HttpRequest& request, int64_t now_ms) {
    const GateRejection rejection = CheckGate(request, /*require_cookie=*/true);
    if (rejection != GateRejection::None) {
        RefuseByGate(connection, rejection);
        return;
    }
    // Path relative to the session prefix: "/" is the page, "/api/v1/..." the API, "/events" the stream.
    const std::string prefix = "/s/" + secrets_.session_prefix;
    HttpRequest relative = request;
    relative.path = request.path.size() > prefix.size() ? request.path.substr(prefix.size()) : "/";
    RouteContext context;
    context.session_prefix = secrets_.session_prefix;
    context.csrf_token = secrets_.csrf_token;
    context.api_version = config_.api_version;
    context.app_version = config_.app_version;
    context.now_ms = now_ms;
    HttpResponse response;
    response.close_after = true;
    switch (router_.Handle(relative, context, response)) {
        case RouteOutcome::EventStream:
            UpgradeToEventStream(connection, now_ms);
            return;
        case RouteOutcome::NotFound:
            response.status = 404;
            response.SetHeader("Content-Type", "text/html; charset=utf-8");
            ApplySecurityHeaders(response, true, false);
            response.SetBody("text/html; charset=utf-8", kMissingPage);
            break;
        case RouteOutcome::Handled:
            break;
    }
    // Every API answer is a per-session document that carries the CSRF token or live state: no store, and the
    // same CSP/nosniff every other answer carries. Asset answers set their own cache rule and are left alone.
    if (relative.path.rfind("/api/", 0) == 0 && response.GetHeader("Cache-Control").empty())
        ApplySecurityHeaders(response, true, false);
    // A HEAD answer is the GET headers without the body (RFC 9110 9.3.2): drop it here, where Content-Length has
    // already been decided from it.
    if (request.method == "HEAD")
        response.head_only = true;
    SendResponse(connection, response);
    connection.closing = true;
}

void WebUiServer::UpgradeToEventStream(Connection& connection, int64_t now_ms) {
    HttpResponse response;
    response.status = 200;
    response.SetHeader("Content-Type", "text/event-stream; charset=utf-8");
    response.SetHeader("Connection", "keep-alive");
    response.SetHeader("X-Accel-Buffering", "no");
    response.stream = true;
    ApplySecurityHeaders(response, true, false);
    // The stream stays open: no Content-Length, no close.
    const std::string head = SerializeHttpResponse(response);
    connection.out.append(head);
    connection.sent = 0;
    connection.stream = true;
    connection.closing = false;
    connection.client_id = next_client_id_++;
    sse_.SetSendFunction([this](uint64_t client, std::string_view bytes) {
        Connection* target = FindConnection(static_cast<WebUiSocket>(client));
        if (!target)
            return false;
        if (target->out.size() - target->sent + bytes.size() > kMaxPendingOutBytes)
            return false;  // the tab stopped reading: drop it instead of buffering for it forever
        target->out.append(bytes);
        return true;
    });
    if (!sse_.AddClient(connection.socket))
        return;
    peak_clients_ = (std::max)(peak_clients_, static_cast<uint64_t>(sse_.client_count()));
    Log(0, "[WebUI.SSE] client connected (" + std::to_string(sse_.client_count()) + " now)");
    (void)now_ms;
    // The first status frame goes out immediately so the page paints without waiting for a change.
    PublishEvent(SseEvent{"status", router_.BuildStatusJson(now_ms)}, now_ms);
    sse_.Tick(now_ms + SseHub::kStatusIntervalMs);
    FlushWrites();
}

void WebUiServer::FlushWrites() {
    std::vector<WebUiSocket> finished;
    for (auto& entry : connections_) {
        Connection& connection = entry.second;
        bool failed = false;
        while (connection.sent < connection.out.size()) {
            const int written = transport_.Send(connection.socket, connection.out.data() + connection.sent,
                                                connection.out.size() - connection.sent);
            if (written < 0) {
                failed = true;  // the transport closed it: the connection and its hub entry go with it
                break;
            }
            if (written == 0)
                break;  // would block; the next tick retries
            connection.sent += static_cast<size_t>(written);
        }
        if (connection.sent >= connection.out.size()) {
            connection.out.clear();
            connection.sent = 0;
            if (connection.closing)
                finished.push_back(entry.first);
        }
        // A page that stopped reading must not let the 4 Hz status stream grow without bound.
        if (!failed && connection.out.size() - connection.sent > kMaxPendingOutBytes)
            failed = true;
        if (failed)
            finished.push_back(entry.first);
    }
    for (WebUiSocket socket : finished)
        CloseConnection(socket);
}

void WebUiServer::CloseConnection(WebUiSocket socket) {
    if (Connection* connection = FindConnection(socket)) {
        if (connection->stream) {
            sse_.RemoveClient(socket);
            Log(0, "[WebUI.SSE] client disconnected (" + std::to_string(sse_.client_count()) + " left)");
        }
    }
    transport_.Close(socket);
    connections_.erase(socket);
}

WebUiServer::Connection* WebUiServer::FindConnection(WebUiSocket socket) {
    auto it = connections_.find(socket);
    return it == connections_.end() ? nullptr : &it->second;
}

void WebUiServer::SendResponse(Connection& connection, const HttpResponse& response) {
    connection.out.append(SerializeHttpResponse(response));
}

void WebUiServer::PublishEvent(const SseEvent& event, int64_t now_ms) {
    if (sse_.client_count() == 0)
        return;
    sse_.Publish(event, now_ms);
    sse_.Tick(now_ms);
    FlushWrites();
}

void WebUiServer::Log(int32_t level, const std::string& line) const {
    if (log_)
        log_(level, line);
}

void WebUiServer::LogRejection(std::string_view reason) {
    const std::string key(reason);
    ++rejection_counts_[key];
    // One line per reason and per 100 repeats: a scan must not turn into a log flood.
    if (rejection_counts_[key] == 1 || rejection_counts_[key] % 100 == 0) {
        Log(1, "[WebUI.Auth] rejected: " + key + " (" + std::to_string(rejection_counts_[key]) + " total)");
    }
}

void WebUiServer::Shutdown(int64_t now_ms) {
    if (!running_)
        return;
    const int64_t uptime = started_ms_ == 0 ? 0 : now_ms - started_ms_;
    Log(0, "[WebUI] idle shutdown (uptime " + std::to_string(uptime) + " ms, " + std::to_string(requests_served_) +
               " requests, peak " + std::to_string(peak_clients_) + " clients)");
    for (auto& entry : connections_)
        transport_.Close(entry.first);
    connections_.clear();
    // The hub holds socket numbers that winsock may hand out again; a restarted server must not write a page's
    // frames to a stranger, and the idle rule must not stay Active because of a client that no longer exists.
    sse_ = ::ce::frontend::webui::SseHub();
    transport_.StopListening();
    running_ = false;
    stop_requested_ = true;
}

}  // namespace ce::frontend::webui
