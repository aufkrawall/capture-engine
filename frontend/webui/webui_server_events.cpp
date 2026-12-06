// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// What the server publishes besides the status sample (llm-wiki/webui-plan.md 5.6, webui_events.h): the events the
// app's event loop hands over, and the settings revision the status document carries. Split out of webui_server.cpp,
// which sits at the file-size ceiling, and tested in tests/test_webui_events.cpp.
#include "frontend/webui/webui_server.h"

namespace ce::frontend::webui {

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
