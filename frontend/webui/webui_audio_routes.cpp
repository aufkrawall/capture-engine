// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/webui/webui_audio_routes.h"

#include "frontend/webui/webui_json.h"
#include "frontend/webui/webui_router.h"

#include <string>

namespace ce::frontend::webui {
namespace {

constexpr std::string_view kLevelsPath = "api/v1/audio/levels";
constexpr std::string_view kListenPath = "api/v1/audio/listen";
constexpr size_t kMaxBodyBytes = 1024;

void WriteAnswer(HttpResponse& out, const JsonWriter& writer) {
    if (!writer.complete()) {
        WebUiRouter::WriteError(out, 500, "internal", "The server could not build the answer.");
        return;
    }
    out.status = 200;
    out.SetHeader("Content-Type", "application/json; charset=utf-8");
    out.body = writer.str();
}

}  // namespace

bool WebUiAudioRoutes::Handle(const HttpRequest& request, std::string_view path, HttpResponse& out) {
    if (!path.empty() && path.front() == '/')
        path.remove_prefix(1);
    if (path == kLevelsPath) {
        if (request.method == "GET" || request.method == "HEAD")
            WriteLevels(out);
        else
            WebUiRouter::WriteError(out, 405, "method_not_allowed", "This address only answers GET.");
        return true;
    }
    if (path == kListenPath) {
        if (request.method == "POST")
            Listen(request, out);
        else
            WebUiRouter::WriteError(out, 405, "method_not_allowed", "This address only accepts POST.");
        return true;
    }
    return false;
}

void WebUiAudioRoutes::WriteLevels(HttpResponse& out) {
    const AudioLevels levels = runtime_.ReadAudioLevels();
    if (!levels.available) {
        WebUiRouter::WriteError(out, 503, "audio_unavailable", "Windows does not list its sound devices right now.");
        return;
    }
    JsonWriter writer(2048);
    writer.BeginObject();
    writer.Key("endpoints");
    writer.BeginArray();
    for (const AudioLevelEntry& entry : levels.endpoints) {
        writer.BeginObject();
        writer.Key("id");
        writer.String(entry.id);
        writer.Key("kind");
        writer.String(entry.capture ? "capture" : "render");
        writer.Key("default");
        writer.Bool(entry.is_default);
        writer.Key("communications");
        writer.Bool(entry.is_communications);
        writer.Key("level");
        if (entry.level)
            writer.Unsigned(*entry.level);
        else
            writer.Null();
        writer.EndObject();
    }
    writer.EndArray();
    writer.EndObject();
    WriteAnswer(out, writer);
}

void WebUiAudioRoutes::Listen(const HttpRequest& request, HttpResponse& out) {
    JsonLimits limits;
    limits.max_bytes = kMaxBodyBytes;
    limits.max_depth = 2;
    limits.max_values = 8;
    JsonValue body;
    const JsonValue* device = nullptr;
    if (request.body.size() <= kMaxBodyBytes && ParseJson(request.body, body, limits).ok() &&
        body.kind == JsonKind::Object)
        device = body.Member("device");
    if (!device || device->kind != JsonKind::String) {
        WebUiRouter::WriteError(out, 400, "invalid_body", "Send {\"device\":\"<microphone id>\"}.");
        return;
    }
    const ListenOutcome outcome = runtime_.ListenToMicrophone(device->text);
    switch (outcome) {
        case ListenOutcome::Listening:
        case ListenOutcome::Stopped: {
            const bool listening = outcome == ListenOutcome::Listening;
            JsonWriter writer(64);
            writer.BeginObject();
            writer.Key("listening");
            writer.Bool(listening);
            writer.Key("seconds");
            writer.Unsigned(listening ? kMicrophoneTestSeconds : 0);
            writer.EndObject();
            WriteAnswer(out, writer);
            return;
        }
        case ListenOutcome::UnknownDevice:
            WebUiRouter::WriteError(out, 404, "unknown_microphone", "That microphone is not connected.");
            return;
        case ListenOutcome::Denied:
            WebUiRouter::WriteError(out, 403, "microphone_denied",
                                    "Windows does not let apps use the microphone. Turn on \"Let desktop apps access "
                                    "your microphone\" in its privacy settings.");
            return;
        case ListenOutcome::Failed:
            WebUiRouter::WriteError(out, 503, "microphone_failed",
                                    "The microphone could not be opened. Another program may be using it alone.");
            return;
    }
}

}  // namespace ce::frontend::webui
