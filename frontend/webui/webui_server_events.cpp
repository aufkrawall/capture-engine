// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// What the server publishes besides the status sample (llm-wiki/webui-plan.md 5.6, webui_events.h): the events the
// app's event loop hands over, and the settings revision the status document carries. Split out of webui_server.cpp,
// which sits at the file-size ceiling, and tested in tests/test_webui_events.cpp.
#include "frontend/webui/webui_server.h"

namespace ce::frontend::webui {
namespace {

const char* kMissingPageBody =
    "<!doctype html><html lang=\"en\"><head><meta charset=\"utf-8\"><meta name=\"color-scheme\" "
    "content=\"dark light\"><title>Capture Engine</title></head><body><main><h1>Page not found</h1>"
    "<p>Open Capture Engine from the tray icon.</p></main></body></html>";

bool HasRoutePrefix(std::string_view path, std::string_view prefix) {
    return path == prefix || (path.size() > prefix.size() && path.substr(0, prefix.size()) == prefix &&
                              path[prefix.size()] == '/');
}

}  // namespace

bool WebUiServer::IsBlockingRoute(std::string_view relative_path) {
    return HasRoutePrefix(relative_path, "/api/v1/games") || HasRoutePrefix(relative_path, "/api/v1/library") ||
           HasRoutePrefix(relative_path, "/api/v1/benchmarks") ||
           HasRoutePrefix(relative_path, "/api/v1/diagnostics") ||
           relative_path == "/api/v1/overlay/preview" || relative_path == "/api/v1/camera/preview" ||
           relative_path == "/api/v1/commands/target/launch" || relative_path == "/api/v1/settings/pick_folder" ||
           relative_path == "/api/v1/devices" || relative_path == "/api/v1/setup" ||
           HasRoutePrefix(relative_path, "/api/v1/audio");
}

void WebUiServer::FinalizeGatedResponse(const HttpRequest& relative, RouteOutcome outcome, bool head_only,
                                        HttpResponse& response) const {
    if (outcome == RouteOutcome::NotFound) {
        response.status = 404;
        response.SetHeader("Content-Type", "text/html; charset=utf-8");
        ApplySecurityHeaders(response, true, false);
        response.SetBody("text/html; charset=utf-8", kMissingPageBody);
    }
    // Every API answer is a per-session document that carries the CSRF token or live state: no store, and the
    // same CSP/nosniff every other answer carries. Asset answers set their own cache rule and are left alone.
    if (relative.path.rfind("/api/", 0) == 0 && response.GetHeader("Cache-Control").empty())
        ApplySecurityHeaders(response, true, false);
    // A HEAD answer is the GET headers without the body (RFC 9110 9.3.2): drop it here, where Content-Length has
    // already been decided from it.
    if (head_only)
        response.head_only = true;
}

void WebUiServer::DeliverCompletedWork() {
    std::deque<CompletedWork> ready;
    {
        std::lock_guard<std::mutex> lock(completed_mutex_);
        if (completed_work_.empty())
            return;
        ready.swap(completed_work_);
    }
    for (CompletedWork& item : ready) {
        Connection* connection = FindConnection(item.socket);
        if (!connection || connection->id != item.connection_id)
            continue;  // peer closed before the worker finished; drop cleanly
        connection->pending_worker = false;
        SendResponse(*connection, item.response);
        connection->closing = true;
    }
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

void WebUiServer::DeliverRuntimeEvents(int64_t now_ms) {
    // One drain and one publish pass, never a wait: an event that arrives after this returns is delivered on the next
    // tick. The queue is drained with no page connected too, so a screenshot taken while nothing was open does not
    // arrive minutes later at the next page - that page loads the state the event named anyway.
    std::vector<RuntimeEvent> events;
    runtime_.DrainRuntimeEvents(events);
    if (sse_.client_count() == 0)
        return;
    for (const RuntimeEvent& event : events) {
        SseEvent frame;
        if (DescribeRuntimeEvent(event, frame))
            Broadcast(frame, now_ms);
    }
}

void WebUiServer::PublishSettingsRevision(uint64_t revision, int64_t now_ms) {
    if (!settings_revision_known_) {
        // The first sample of a session only records where the store stands: a page that connects loads the snapshot
        // with exactly this revision, so announcing it would reload the document it just read.
        settings_revision_known_ = true;
        settings_revision_ = revision;
        return;
    }
    if (revision == settings_revision_)
        return;
    // One line per change: a revision that moved without this page writing it is what an operator greps for when an
    // editor reloads by itself. The count says how many pages were told.
    Log(0, "[WebUI.SSE] settings revision " + std::to_string(settings_revision_) + " -> " +
               std::to_string(revision) + " (announced, " + std::to_string(sse_.client_count()) + " connected)");
    settings_revision_ = revision;
    Broadcast(SseEvent{event_names::kSettings, DescribeSettingsRevision(revision)}, now_ms);
}

}  // namespace ce::frontend::webui
