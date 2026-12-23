// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The payloads of the page's events (webui_events.h). Nothing here reads a clock, allocates unboundedly or touches
// the runtime: an event in, one JSON document out.
#include "frontend/webui/webui_events.h"

#include "frontend/webui/webui_json.h"

namespace ce::frontend::webui {
namespace {

// The plan's word for a transition (llm-wiki/webui-plan.md 5.6): a recording that is starting or live has started,
// one that is stopping or idle has stopped. The names compared here are the status document's own.
const char* RecordingTransitionPhase(const std::string& state) {
    return state == "starting" || state == "live" ? "started" : "stopped";
}

// The three members a recording or replay document carries: which recording it belongs to, the leaf name of the file
// and the runtime's diagnostic (empty when it had none).
void WriteFile(JsonWriter& writer, const RuntimeEvent& event) {
    writer.Key("recordingId");
    writer.Unsigned(event.recording_id);
    writer.Key("file");
    writer.String(event.file);
    writer.Key("message");
    writer.String(event.message);
}

}  // namespace

bool DescribeRuntimeEvent(const RuntimeEvent& event, SseEvent& out) {
    JsonWriter writer(256);
    writer.BeginObject();
    switch (event.kind) {
        case RuntimeEventKind::RecordingState:
            out.name = event_names::kRecording;
            writer.Key("phase");
            writer.String(RecordingTransitionPhase(event.state));
            writer.Key("state");
            writer.String(event.state);
            writer.Key("mode");
            writer.String(event.mode);
            WriteFile(writer, event);
            break;
        case RuntimeEventKind::RecordingFinalized:
            // A finalized recording is the end of a recording; a failed one says why, and the page shows that.
            out.name = event_names::kRecording;
            writer.Key("phase");
            writer.String(event.ok ? "finalized" : "failed");
            WriteFile(writer, event);
            break;
        case RuntimeEventKind::RecordingRecovered:
            // A repaired recording whose repair itself failed is a failure, not a recovery.
            out.name = event_names::kRecording;
            writer.Key("phase");
            writer.String(event.ok ? "recovered" : "failed");
            WriteFile(writer, event);
            break;
        case RuntimeEventKind::ReplaySaved:
            out.name = event_names::kReplay;
            writer.Key("ok");
            writer.Bool(event.ok);
            WriteFile(writer, event);
            break;
        case RuntimeEventKind::Screenshot:
            out.name = event_names::kScreenshot;
            writer.Key("ok");
            writer.Bool(event.ok);
            writer.Key("file");
            writer.String(event.file);
            writer.Key("count");
            writer.Unsigned(event.file_count);
            writer.Key("message");
            writer.String(event.message);
            break;
        case RuntimeEventKind::HotkeyCaptured:
            out.name = event_names::kHotkey;
            writer.Key("combo");
            writer.String(event.combo);
            break;
        case RuntimeEventKind::CommandCompleted:
            out.name = event_names::kCommand;
            writer.Key("request");
            writer.Unsigned(event.request);
            writer.Key("ok");
            writer.Bool(event.ok);
            writer.Key("canceled");
            writer.Bool(event.canceled);
            writer.Key("message");
            writer.String(event.message);
            break;
    }
    writer.EndObject();
    if (!writer.complete())
        return false;
    out.data = writer.str();
    return true;
}

std::string DescribeSettingsRevision(uint64_t revision) {
    JsonWriter writer(64);
    writer.BeginObject();
    writer.Key("revision");
    writer.Unsigned(revision);
    writer.EndObject();
    return writer.complete() ? writer.str() : std::string("{}");
}

}  // namespace ce::frontend::webui
