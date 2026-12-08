// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/webui/webui_server.h"
#include "frontend/webui/webui_settings_api.h"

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
constexpr size_t kMaxBufferedBytes = 192 * 1024;  // raised to fit the one large-body route's limit, see Start()
// What a client that stopped reading may leave queued before it is dropped. A status frame is well under 2 KiB
// and four go out per second, so this holds minutes of frames for a slow reader and nothing for a dead one.
constexpr size_t kMaxPendingOutBytes = 256 * 1024;
// The longest the loop thread sleeps. Every state has an earlier deadline (status, header, token, idle), so this only
// bounds a deadline the computation might miss; a stop, a token and an event wake the loop through the transport.
constexpr int kMaxPollWaitMs = 60000;
// How much a connection that is not parsed any more (closing, or an event stream) may send per tick before the loop
// moves on; the rest waits for the next poll.
constexpr int kMaxDiscardReadsPerTick = 8;
// The server's own connection cap, whatever the configuration asks for (invariant 5.3).
constexpr size_t kConnectionCeiling = 32;
// Events other threads published that the loop has not delivered yet. The loop drains them on every tick, so this
// only bounds a burst that outruns one tick.
constexpr size_t kMaxQueuedEvents = 256;

int64_t SteadyNowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

}  // namespace

int64_t WebUiNowMs() {
    return SteadyNowMs();
}

namespace {

// The two pages are served under the same CSP as everything else, which forbids an inline <style> - and a page that
// may be shown without the session cookie cannot load the bundle's style sheets either. So they carry no styling of
// their own: the color-scheme meta (markup, not style) lets the browser draw them in its own dark scheme.
const char* kExpiredPage =
    "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\"><meta name=\"color-scheme\" "
    "content=\"dark light\"><title>Capture Engine</title></head><body><main><h1>This link has expired</h1>"
    "<p>Click the Capture Engine tray icon to open it again.</p></main></body></html>";

const char* kMissingPage =
    "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\"><meta name=\"color-scheme\" "
    "content=\"dark light\"><title>Capture Engine</title></head><body><main><h1>Page not found</h1>"
    "<p>Open Capture Engine from the tray icon.</p></main></body></html>";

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
      runtime_(runtime),
      // The router writes the lines its own routes decide through the same sink; log_ is declared and initialized before
      // router_, so the move above does not reach it.
      router_(runtime, assets_, preferences, log_, config_.segment_cache_root),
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
    // The INI import is the one route whose body may exceed the default: the parser admits it for that exact path under
    // this session's secret prefix only, so a peer that does not know the prefix still meets the default bound.
    config_.http_limits.large_body_path =
        "/s/" + secrets_.session_prefix + std::string(settings_api::kImportPreviewPath);
    config_.http_limits.large_body_bytes = settings_api::kMaxImportBodyBytes;
    max_buffered_bytes_ = std::max(kMaxBufferedBytes, config_.http_limits.large_body_bytes +
                                                          config_.http_limits.header_bytes +
                                                          config_.http_limits.request_line_bytes);
    uint16_t port = 0;
    if (!transport_.Listen(port, error))
        return false;
    port_ = port;
    running_ = true;
    stop_requested_ = false;
    ResetHub();
    idle_ = IdleStateMachine(config_.idle_timeout_ms);
    // A fresh session announces changes from now on; the revision it starts at is not news to a page that has just
    // loaded the snapshot.
    settings_revision_ = 0;
    settings_revision_known_ = false;
    {
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        accepting_ = true;
        inbox_.clear();
    }
    Log(0, "[WebUI] listening on 127.0.0.1:" + std::to_string(port_));
    return true;
}

bool WebUiServer::accepting_links() const {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    return accepting_;
}

void WebUiServer::StopAccepting() {
    std::lock_guard<std::mutex> lock(lifecycle_mutex_);
    accepting_ = false;
    inbox_.clear();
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
    StopAccepting();
    stop_requested_ = true;
    // The loop may be asleep until its next deadline (up to a minute): the wake ends that wait now.
    transport_.Wake();
    if (thread_) {
        thread_->join();
        thread_.reset();
    }
    // The loop thread is joined: its counters are this thread's to read now.
    if (running_)
        LogClosingSummaries();
    for (auto& entry : connections_)
        transport_.Close(entry.first);
    connections_.clear();
    // Sockets are closed here rather than through CloseConnection, so the hub is cleared as a whole.
    ResetHub();
    transport_.StopListening();
    if (running_) {
        Log(0, "[WebUI] server stopped");
        running_ = false;
    }
}

std::string WebUiServer::IssueBootstrapToken(int64_t now_ms) {
    std::string token;
    bool closed = false;
    {
        // The loop decides to close under this same lock, so a link is either issued before that check (and keeps
        // the server alive) or refused after it. Never a link to a listener that is about to close.
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        closed = !accepting_;
        if (!closed)
            token = tokens_.Issue(random_, now_ms);
    }
    if (closed) {
        Log(0, "[WebUI.Auth] no token: this session has closed");
        return token;
    }
    if (token.empty()) {
        Log(2, "[WebUI.Auth] could not generate a bootstrap token");
        return token;
    }
    Log(0, "[WebUI.Auth] token issued");
    // The loop may sleep until an idle deadline that this link just cancelled; let it recompute.
    transport_.Wake();
    return token;
}

void WebUiServer::PublishEvent(SseEvent event) {
    {
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        if (!accepting_)
            return;
        if (inbox_.size() >= kMaxQueuedEvents) {
            inbox_.pop_front();  // the oldest goes: a page that missed it reloads its state on the next status frame
            ++events_dropped_;
        }
        inbox_.push_back(std::move(event));
    }
    transport_.Wake();
}

void WebUiServer::DeliverQueuedEvents(int64_t now_ms) {
    std::deque<SseEvent> events;
    uint64_t dropped = 0;
    {
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        events.swap(inbox_);
        dropped = events_dropped_;
    }
    if (dropped != events_dropped_logged_) {
        Log(1, "[WebUI.SSE] event queue full: " + std::to_string(dropped) + " events dropped in total");
        events_dropped_logged_ = dropped;
    }
    for (const SseEvent& event : events)
        Broadcast(event, now_ms);
}

std::string WebUiServer::BootstrapUrl(std::string_view token) const {
    return BuildBootstrapUrl(port_, secrets_.session_prefix, token);
}

void WebUiServer::LoopThread() {
    // The server never competes with capture, encode or hook threads (invariant 8).
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    while (!stop_requested_ && running_)
        Tick(SteadyNowMs(), kMaxPollWaitMs, /*reread_clock=*/true);
}

void WebUiServer::RunOnce(int64_t now_ms, int poll_timeout_ms) {
    Tick(now_ms, poll_timeout_ms, /*reread_clock=*/false);
}

void WebUiServer::Tick(int64_t now_ms, int max_wait_ms, bool reread_clock) {
    if (!running_)
        return;
    if (started_ms_ == 0)
        started_ms_ = now_ms;
    WebUiPhase phase = WebUiPhase::Active;
    {
        // The same lock IssueBootstrapToken takes: see there.
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        tokens_.PruneExpired(now_ms);
        phase = idle_.Observe(IdleStateMachine::Observation{now_ms, tokens_.HasPending(now_ms), sse_.client_count()});
        if (phase == WebUiPhase::Closed) {
            accepting_ = false;
            inbox_.clear();
        }
    }
    if (phase == WebUiPhase::Closed) {
        Shutdown(now_ms, "idle");
        return;
    }
    // Sleep until the next thing that is due, not on a fixed period: an idle server wakes for its idle deadline and
    // nothing else, and a connected page gets its status frame on the 250 ms grid instead of the next 200 ms tick
    // after it (which made 4 Hz into 2.5 Hz). Bytes, a writable socket and Wake() end the wait early.
    const int64_t wait = (std::min)(static_cast<int64_t>((std::max)(max_wait_ms, 0)), NextDeadlineDelayMs(now_ms));
    WebUiPollReady ready;
    if (!transport_.Poll(static_cast<int>(wait), BuildPollInterest(), ready)) {
        Log(2, "[WebUI] the listener failed; closing the server");
        StopAccepting();
        Shutdown(now_ms, "listener-failure");
        return;
    }
    // What arrived during a long wait is served at the time it arrived: an accept stamped with the time the wait
    // began would start its header deadline up to a minute early.
    if (reread_clock)
        now_ms = SteadyNowMs();
    DeliverQueuedEvents(now_ms);
    DeliverRuntimeEvents(now_ms);
    ObserveReadable(ready.readable, now_ms);
    FlushWrites();
    sse_.Tick(now_ms);
    PublishStatusIfDue(now_ms);
    ExpireHeaderDeadlines(now_ms);
    FlushWrites();
    LogStreamSummary(now_ms, /*closing=*/false);
}

int64_t WebUiServer::NextDeadlineDelayMs(int64_t now_ms) const {
    int64_t delay = kMaxPollWaitMs;
    auto consider = [&](int64_t due_ms) { delay = (std::min)(delay, (std::max)(int64_t{0}, due_ms - now_ms)); };
    // The status sample also carries the SSE pings, which fall due on the same ticks.
    if (sse_.client_count() > 0)
        consider(last_status_publish_ms_ + SseHub::kStatusIntervalMs);
    for (const auto& entry : connections_) {
        const Connection& connection = entry.second;
        if (!connection.stream && !connection.closing)
            consider(connection.accepted_ms + config_.header_deadline_ms + 1);  // ExpireHeaderDeadlines uses '>'
    }
    const int64_t idle_left = idle_.RemainingMs(now_ms);
    if (idle_left >= 0)
        consider(now_ms + idle_left);
    const int64_t token_expiry = tokens_.NextExpiryMs();
    if (token_expiry >= 0)
        consider(token_expiry);
    return delay;
}

WebUiPollInterest WebUiServer::BuildPollInterest() const {
    WebUiPollInterest interest;
    interest.accept = connections_.size() < MaxConnections();
    for (const auto& entry : connections_) {
        if (entry.second.sent < entry.second.out.size())
            interest.want_write.push_back(entry.first);
    }
    return interest;
}

size_t WebUiServer::MaxConnections() const {
    return (std::min)(config_.max_connections, kConnectionCeiling);
}

void WebUiServer::PublishStatusIfDue(int64_t now_ms) {
    // A connected page gets a status sample at most four times a second, whether or not the runtime spoke: the page
    // never polls, so this is how a change reaches it.
    if (sse_.client_count() == 0 || now_ms - last_status_publish_ms_ < SseHub::kStatusIntervalMs)
        return;
    last_status_publish_ms_ = now_ms;
    // The revision this sample carries is the one the `settings` event announces, so the two documents cannot name
    // different revisions and the event costs no second runtime call.
    std::optional<uint64_t> revision;
    Broadcast(SseEvent{event_names::kStatus, router_.BuildStatusJson(now_ms, &revision)}, now_ms);
    if (revision)
        PublishSettingsRevision(*revision, now_ms);
}

void WebUiServer::ExpireHeaderDeadlines(int64_t now_ms) {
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
        if (connections_.size() >= MaxConnections())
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
    if (connection.closing || connection.stream) {
        // One request per connection, and a stream only writes: nothing more is parsed here, or a second request in
        // the same packet would be answered after "Connection: close". What the peer sends is read and dropped, so
        // the close that follows the answer is not turned into a reset by unread bytes, and its end is noticed.
        for (int round = 0; round < kMaxDiscardReadsPerTick; ++round) {
            const int received = transport_.Receive(connection.socket, buffer, sizeof(buffer));
            if (received == -2)
                return;
            if (received <= 0) {
                CloseConnection(connection.socket);
                return;
            }
        }
        return;
    }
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
        if (connection.in.size() > max_buffered_bytes_) {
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
        RefuseByGate(connection, rejection, now_ms);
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
                LogRejection("token", now_ms);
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

void WebUiServer::RefuseByGate(Connection& connection, GateRejection rejection, int64_t now_ms) {
    LogRejection(GateRejectionName(rejection), now_ms);
    HttpResponse response;
    WebUiRouter::WriteError(response, rejection == GateRejection::Method ? 405 : 403, "forbidden",
                            "Capture Engine refused this request.");
    response.close_after = true;
    SendResponse(connection, response);
    connection.closing = true;
}

void WebUiServer::HandleGated(Connection& connection, const HttpRequest& request, int64_t now_ms) {
    const GateRejection rejection = CheckGate(request, /*require_cookie=*/true);
    if (rejection != GateRejection::None) {
        RefuseByGate(connection, rejection, now_ms);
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
    if (!sse_.AddClient(connection.socket, now_ms))
        return;
    peak_clients_ = (std::max)(peak_clients_, static_cast<uint64_t>(sse_.client_count()));
    Log(0, "[WebUI.SSE] client connected (" + std::to_string(sse_.client_count()) + " now)");
    // The first status frame goes out immediately so the page paints without waiting for a change: a new client has
    // sent nothing yet, so the hub's 250 ms window does not hold it back. The sample restarts the 4 Hz grid.
    last_status_publish_ms_ = now_ms;
    std::optional<uint64_t> revision;
    Broadcast(SseEvent{event_names::kStatus, router_.BuildStatusJson(now_ms, &revision)}, now_ms);
    if (revision)
        PublishSettingsRevision(*revision, now_ms);
}

void WebUiServer::ResetHub() {
    // The hub holds socket numbers that winsock may hand out again; a restarted server must not write a page's frames
    // to a stranger, and the idle rule must not stay Active because of a client that no longer exists.
    sse_ = ::ce::frontend::webui::SseHub();
    sse_.SetSendFunction([this](uint64_t client, std::string_view bytes) {
        Connection* target = FindConnection(static_cast<WebUiSocket>(client));
        if (!target)
            return false;
        if (target->out.size() - target->sent + bytes.size() > kMaxPendingOutBytes) {
            // The tab stopped reading: the hub drops it, and the socket must go with it. Left open, a page that
            // resumes reading would get the backlog and then silence - no status, no ping, no error - so its
            // EventSource would never reconnect and it would show a frozen state for good.
            target->abandoned = true;
            return false;
        }
        target->out.append(bytes);
        return true;
    });
}

void WebUiServer::FlushWrites() {
    std::vector<WebUiSocket> finished;
    for (auto& entry : connections_) {
        Connection& connection = entry.second;
        bool failed = connection.abandoned;
        while (!failed && connection.sent < connection.out.size()) {
            const int written = transport_.Send(connection.socket, connection.out.data() + connection.sent,
                                                connection.out.size() - connection.sent);
            if (written < 0) {
                failed = true;  // the peer is gone: the connection and its hub entry go with it
                break;
            }
            if (written == 0)
                break;  // would block: the poll's write interest wakes the loop once the peer reads again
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
            Log(connection->abandoned ? 1 : 0,
                std::string(connection->abandoned ? "[WebUI.SSE] dropped a client that stopped reading ("
                                                  : "[WebUI.SSE] client disconnected (") +
                    std::to_string(sse_.client_count()) + " left)");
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

void WebUiServer::Broadcast(const SseEvent& event, int64_t now_ms) {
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

void WebUiServer::LogRejection(std::string_view reason, int64_t now_ms) {
    const std::string key(reason);
    const size_t total = ++rejection_counts_[key];
    // The first rejection per reason, then at most one line a minute that says how many it stands for: a scan must
    // not turn into a log flood. Every 100th, as before, left a burst of 99 unreported for good.
    if (rejection_gate_.Observe(key, {}, now_ms))
        Log(1, "[WebUI.Auth] rejected: " + key + " (" + std::to_string(total) + " total)");
}

void WebUiServer::LogStreamSummary(int64_t now_ms, bool closing) {
    // While a page is connected, one line a minute says what its stream carried (plan section 11). The 250 ms status
    // grid keeps the loop awake meanwhile, so the line needs no deadline of its own; a window that outlived its pages
    // is reported when the next one connects or when the session ends.
    const SseHub::Statistics& now = sse_.statistics();
    if (!closing && summary_start_ms_ < 0) {
        if (sse_.client_count() > 0) {
            summary_start_ms_ = now_ms;
            summary_baseline_ = now;
        }
        return;
    }
    if (summary_start_ms_ < 0 || (!closing && (sse_.client_count() == 0 || now_ms - summary_start_ms_ < 60000)))
        return;
    const SseHub::Statistics& base = summary_baseline_;
    const uint64_t status_sent = now.status_sent - base.status_sent;
    const uint64_t unchanged = now.status_unchanged - base.status_unchanged;
    const uint64_t events = now.events_forwarded - base.events_forwarded;
    const uint64_t pings = now.pings - base.pings;
    const uint64_t dropped = now.clients_dropped - base.clients_dropped;
    if (status_sent + unchanged + events + pings + dropped != 0) {
        const std::string window =
            closing ? "at close" : "last " + std::to_string((now_ms - summary_start_ms_) / 1000) + " s";
        Log(0, "[WebUI.SSE] " + window + ": " + std::to_string(status_sent) + " status frames, " +
                   std::to_string(unchanged) + " unchanged samples skipped, " + std::to_string(events) + " events, " +
                   std::to_string(pings) + " pings, " + std::to_string(dropped) + " clients dropped; " +
                   std::to_string(sse_.client_count()) + " connected");
    }
    summary_start_ms_ = closing ? -1 : now_ms;
    summary_baseline_ = now;
}

void WebUiServer::LogClosingSummaries() {
    // What the minute lines did not carry yet: the stream's last window and the rejections folded since their line.
    LogStreamSummary(0, /*closing=*/true);
    rejection_gate_.TakeAllSuppressed([&](const std::string& reason, uint64_t) {
        Log(1, "[WebUI.Auth] rejected: " + reason + " (" + std::to_string(rejection_counts_[reason]) + " total)");
    });
}

void WebUiServer::Shutdown(int64_t now_ms, const char* reason) {
    if (!running_)
        return;
    LogClosingSummaries();
    const int64_t uptime = started_ms_ == 0 ? 0 : now_ms - started_ms_;
    Log(0, std::string("[WebUI] ") + reason + " shutdown (uptime " + std::to_string(uptime) + " ms, " +
               std::to_string(requests_served_) + " requests, peak " + std::to_string(peak_clients_) + " clients)");
    for (auto& entry : connections_)
        transport_.Close(entry.first);
    connections_.clear();
    ResetHub();
    transport_.StopListening();
    running_ = false;
    stop_requested_ = true;
    // The listener is closed and no request can be answered any more: what this session owned ends here, on this
    // thread, so an idle close tears the agent down exactly as the tray's own Stop does. Nothing of the server may run
    // in it - the callback is the caller's, and it runs after every connection is closed.
    if (config_.on_session_end)
        config_.on_session_end();
}

}  // namespace ce::frontend::webui
