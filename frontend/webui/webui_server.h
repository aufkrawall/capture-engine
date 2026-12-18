// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The loopback HTTP server (llm-wiki/webui.md, invariant 5 and 3 "Threads").
//
// One thread runs a deadline-driven poll loop over the injected transport: accept up to 32 connections,
// read one request per connection under a 10 s header deadline, pass it through the bootstrap route or the
// request gate, hand it to the router, and flush the answers. SSE clients never leave the loop; they are
// registered in the hub and written from the same thread, so no page state is shared between threads.
//
// The clock, the transport and the random source are injected. That is what makes the idle shutdown, the
// header deadline, every gate rejection and the event coalescing unit testable without a socket or a sleep.

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "frontend/app/log_change_gate.h"
#include "frontend/webui/webui_auth.h"
#include "frontend/webui/webui_events.h"
#include "frontend/webui/webui_http.h"
#include "frontend/webui/webui_idle.h"
#include "frontend/webui/webui_prefs.h"
#include "frontend/webui/webui_request_gate.h"
#include "frontend/webui/webui_router.h"
#include "frontend/webui/webui_runtime_facade.h"
#include "frontend/webui/webui_sse.h"
#include "frontend/webui/webui_transport.h"
#include "frontend/webui/webui_worker_pool.h"
#include "include/cengine/cengine.h"

namespace ce::frontend::webui {

// 0 = info, 1 = warning, 2 = error; the frontend's own log level numbering.
using WebUiLogSink = std::function<void(int32_t level, const std::string& line)>;

struct WebUiServerConfig {
    std::string api_version = std::to_string(CE_API_VERSION_MAJOR) + "." + std::to_string(CE_API_VERSION_MINOR);
    std::string app_version;
    bool require_csrf = true;
    size_t max_connections = 32;
    // Worker threads for blocking routes (agent IPC, folder picker, previews). 0 keeps all routes on the poll loop.
    size_t worker_threads = 2;
    int64_t header_deadline_ms = 10000;
    int64_t idle_timeout_ms = IdleStateMachine::kDefaultIdleTimeoutMs;
    HttpLimits http_limits{};
    // Called on the loop thread when the server ends this session itself - the idle timer, or a listener failure - so
    // what the session owns ends from the same place that stopped answering. The controller's session uses it to stop
    // the desktop-user agent (webui_agent_session.h); a `Stop()` from the tray thread does not call it, because that
    // caller performs the same teardown itself in the order it chose.
    // Optional override for the media segment cache root read back by WebUiMediaRoutes; empty uses the default
    // per-user cache folder (used by browser tests to isolate reads under a temporary directory).
    std::wstring segment_cache_root;
    std::function<void()> on_session_end;
};

class WebUiServer {
public:
    // `assets` is the caller's packed bundle: the controller loads it from the executable's RCDATA and a test
    // hands over its own, so the served page and the page under test go through exactly one lookup path.
    WebUiServer(WebUiTransport& transport, RuntimeFacade& runtime, PreferencesStore& preferences,
                const AssetBundle& assets, RandomBytes random, WebUiLogSink log, WebUiServerConfig config = {});
    ~WebUiServer();
    WebUiServer(const WebUiServer&) = delete;
    WebUiServer& operator=(const WebUiServer&) = delete;

    // Generates the per-launch secrets and opens the listener. The listener's port is ephemeral: the returned
    // value is what the bootstrap link and the Host check use. On failure the server is left stopped and `error`
    // explains why. No thread is started: `RunLoop()` serves on its own thread, and a test drives `RunOnce()`
    // itself so the clock stays injected.
    bool Start(std::string& error);
    // Starts the poll-loop thread (below normal priority) and the blocking-route worker pool. Idempotent; `Stop()` joins both.
    void RunLoop();
    // Starts the blocking-route worker pool without starting the poll thread (used by RunOnce() worker tests).
    void StartWorkers();
    void Stop();
    bool running() const { return running_; }

    uint16_t port() const { return port_; }
    const std::string& session_prefix() const { return secrets_.session_prefix; }
    const std::string& csrf_token() const { return secrets_.csrf_token; }

    // A single-use bootstrap token and the URL the tray opens; callable from any thread. The empty token means the
    // random source failed or this session has closed (`accepting_links()` tells which): the caller then starts a
    // new session or reports that the page cannot be opened, instead of opening a link that cannot work.
    std::string IssueBootstrapToken(int64_t now_ms);
    std::string BootstrapUrl(std::string_view token) const;
    // False once the idle timer, a listener failure or Stop() ended this session. The loop decides that under the
    // lock IssueBootstrapToken takes, so a link is never issued for a listener that is closing.
    bool accepting_links() const;

    // One poll iteration at `now_ms`, for the tests: the transport may wait up to `poll_timeout_ms`, but never past
    // the server's next deadline (status sample, header deadline, token expiry, idle shutdown). The loop thread runs
    // the same iteration with a long bound and the real clock re-read after the wait.
    void RunOnce(int64_t now_ms, int poll_timeout_ms);
    WebUiPhase phase() const { return idle_.phase(); }
    // Publishes an event to every page; callable from any thread. The event is queued and the loop is woken, so the
    // hub, the connections and the transport stay the loop thread's own. A closed session drops it.
    void PublishEvent(SseEvent event);
    const SseHub::Statistics& sse_statistics() const { return sse_.statistics(); }

private:
    struct Connection {
        WebUiSocket socket = -1;
        uint64_t id = 0;       // monotonic per accepted socket; prevents ABA if winsock reuses a socket number
        std::string in;
        std::string out;
        size_t sent = 0;
        int64_t accepted_ms = 0;
        bool stream = false;          // SSE: kept open, never parsed again
        bool closing = false;         // close once `out` is flushed; further input is read and dropped
        bool abandoned = false;       // a stream whose page stopped reading: the hub gave up on it, so it is closed
        bool pending_worker = false;  // request is executing on a worker thread; response arrives via completed_work_
    };

    struct CompletedWork {
        WebUiSocket socket = -1;
        uint64_t connection_id = 0;
        HttpResponse response;
    };

    void LoopThread();
    void Tick(int64_t now_ms, int max_wait_ms, bool reread_clock);
    int64_t NextDeadlineDelayMs(int64_t now_ms) const;
    WebUiPollInterest BuildPollInterest() const;
    size_t MaxConnections() const;
    void PublishStatusIfDue(int64_t now_ms);
    // Publishes what the app's event loop queued for the page, and the `settings` event a revision change means
    // (webui_events.h). Both are one pass over what is already there: the loop never waits for a runtime event.
    void DeliverRuntimeEvents(int64_t now_ms);
    void DeliverCompletedWork();
    void PublishSettingsRevision(uint64_t revision, int64_t now_ms);
    void FinalizeGatedResponse(const HttpRequest& relative, RouteOutcome outcome, bool head_only,
                               HttpResponse& response) const;
    static bool IsBlockingRoute(std::string_view relative_path);
    void ExpireHeaderDeadlines(int64_t now_ms);
    void ResetHub();
    void Broadcast(const SseEvent& event, int64_t now_ms);
    void DeliverQueuedEvents(int64_t now_ms);
    void StopAccepting();
    void ObserveReadable(const std::vector<WebUiSocket>& readable, int64_t now_ms);
    void AcceptConnections(int64_t now_ms);
    void ReadConnection(Connection& connection, int64_t now_ms);
    void Dispatch(Connection& connection, const HttpRequest& request, int64_t now_ms);
    void HandleBootstrap(Connection& connection, const HttpRequest& request, int64_t now_ms);
    void HandleGated(Connection& connection, const HttpRequest& request, int64_t now_ms);
    GateRejection CheckGate(const HttpRequest& request, bool require_cookie) const;
    void RefuseByGate(Connection& connection, GateRejection rejection, int64_t now_ms);
    void UpgradeToEventStream(Connection& connection, int64_t now_ms);
    void FlushWrites();
    void CloseConnection(WebUiSocket socket);
    Connection* FindConnection(WebUiSocket socket);
    void SendResponse(Connection& connection, const HttpResponse& response);
    void Log(int32_t level, const std::string& line) const;
    void LogRejection(std::string_view reason, int64_t now_ms);
    void LogStreamSummary(int64_t now_ms, bool closing);
    void LogClosingSummaries();
    void Shutdown(int64_t now_ms, const char* reason);

    WebUiTransport& transport_;
    WebUiServerConfig config_;
    RandomBytes random_;
    WebUiLogSink log_;
    const AssetBundle& assets_;
    // The same facade the router holds: the server drains the events a page acts on from its queue
    // (webui_events.h) on its own thread.
    RuntimeFacade& runtime_;
    WebUiRouter router_;
    BootstrapTokens tokens_;
    SseHub sse_;
    IdleStateMachine idle_;
    WebUiSecrets secrets_;
    std::map<WebUiSocket, Connection> connections_;
    std::map<std::string, size_t> rejection_counts_;
    // One line per reason and minute; what no line carried is reported when the session ends.
    ::ce::frontend::ChangeGate rejection_gate_{60000};
    // The stream summary's window: the hub's counters when it began, and when (-1 = no stream since the last line).
    SseHub::Statistics summary_baseline_{};
    int64_t summary_start_ms_ = -1;
    uint16_t port_ = 0;
    // What one connection may buffer before it is refused: the default bound, or the large-body route's limit plus its
    // headers once Start() named that route.
    size_t max_buffered_bytes_ = 192 * 1024;
    int64_t started_ms_ = 0;
    int64_t last_status_publish_ms_ = 0;
    // The settings revision the pages were last told about, from the status snapshot the 4 Hz sample reads anyway: a
    // change becomes the `settings` event, and the first sample only records where the session started.
    uint64_t settings_revision_ = 0;
    bool settings_revision_known_ = false;
    uint64_t requests_served_ = 0;
    uint64_t peak_clients_ = 0;
    uint64_t next_connection_id_ = 0;
    // The only state other threads touch, besides the token table's own lock: whether links and events are still
    // taken, and the events waiting for the loop.
    mutable std::mutex lifecycle_mutex_;
    bool accepting_ = false;
    std::deque<SseEvent> inbox_;
    uint64_t events_dropped_ = 0;
    uint64_t events_dropped_logged_ = 0;  // loop thread only
    // Completed responses produced on worker threads, drained on the poll loop after Wake().
    std::mutex completed_mutex_;
    std::deque<CompletedWork> completed_work_;
    WebUiWorkerPool workers_;
    // Written from the tray thread (Stop) and read from the loop thread, so neither is a plain bool.
    std::atomic<bool> running_{false};
    std::atomic<bool> stop_requested_{false};
    std::unique_ptr<class WebUiServerThread> thread_;
};

// Loads the packed asset bundle from the executable's RCDATA (product build). Returns false and explains why
// when the resource is missing or stale, which the caller logs and treats as "no UI available".
bool LoadAssetBundleFromResource(AssetBundle& bundle, std::string& error);

// The monotonic millisecond clock the server, its tokens and its idle timer run on. One definition so a token
// issued by the tray and a request served by the loop cannot disagree about "now".
int64_t WebUiNowMs();

}  // namespace ce::frontend::webui
