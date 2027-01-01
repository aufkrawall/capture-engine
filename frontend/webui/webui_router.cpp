// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/webui/webui_router.h"

#include "frontend/webui/webui_json.h"
#include "include/cengine/cengine.h"

#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace ce::frontend::webui {
namespace {

void WriteJson(HttpResponse& out, const JsonWriter& writer) {
    // The caller owns `status`: an error document must keep the status it was written for.
    out.SetHeader("Content-Type", "application/json; charset=utf-8");
    out.body = writer.complete() ? writer.str() : std::string("{\"error\":\"internal\",\"message\":\"The server could not "
                                                        "build the answer.\"}");
}

RecordingMode ParseMode(std::string_view text) {
    if (text == "video")
        return RecordingMode::Video;
    if (text == "replay_buffer" || text == "replay")
        return RecordingMode::ReplayBuffer;
    if (text == "audio")
        return RecordingMode::Audio;
    if (text == "stream")
        return RecordingMode::Stream;
    return RecordingMode::None;
}

// A reading as a number, or null when the runtime did not measure it.
template <class T>
void WriteOptional(JsonWriter& writer, std::string_view key, const std::optional<T>& value) {
    writer.Key(key);
    if (value)
        writer.Unsigned(static_cast<uint64_t>(*value));
    else
        writer.Null();
}

}  // namespace

void WebUiRouter::WriteError(HttpResponse& out, int status, std::string_view code, std::string_view message) {
    JsonWriter writer(256);
    writer.BeginObject();
    writer.Key("error");
    writer.String(code);
    writer.Key("message");
    writer.String(message);
    writer.EndObject();
    out.status = status;
    WriteJson(out, writer);
}

WebUiRouter::WebUiRouter(RuntimeFacade& runtime, const AssetBundle& assets, PreferencesStore& preferences,
                         const WebUiGamesRoutes::LogSink& log, std::wstring segment_cache_root)
    : runtime_(runtime), assets_(assets), preferences_(preferences), settings_(runtime, log, &preferences_),
      overlay_(runtime), camera_(runtime), audio_(runtime), hotkey_(runtime), setup_(runtime), games_(runtime, log, &preferences_),
      media_(runtime, std::move(segment_cache_root), log),
      benchmarks_(runtime), diagnostics_(runtime, log), thumbnail_(runtime, std::wstring(), log), library_(runtime, log) {}

std::string WebUiRouter::BuildStatusJson(int64_t now_ms, std::optional<uint64_t>* settings_revision) const {
    (void)now_ms;
    StatusSnapshot status;
    const bool have_runtime = runtime_.GetStatus(status);
    // The revision is reported only when the runtime answered: a gone runtime's zero is not a revision a page should
    // compare against, and the server treats "nothing" as no news.
    if (settings_revision) {
        if (have_runtime)
            *settings_revision = status.settings_revision;
        else
            *settings_revision = std::nullopt;
    }
    JsonWriter writer(2048);
    writer.BeginObject();
    writer.Key("state");
    writer.String(have_runtime ? RuntimeStateName(status.runtime_state) : "stopped");
    writer.Key("recording");
    writer.BeginObject();
    writer.Key("state");
    writer.String(RecordingStateName(status.recording.state));
    writer.Key("mode");
    writer.String(RecordingModeName(status.recording.mode));
    // A reading the runtime did not measure is null, never 0: a zero would show a recording that is not running.
    const RecordingSnapshot& recording = status.recording;
    std::optional<uint64_t> elapsed_ms;
    if (recording.elapsed_ms)
        elapsed_ms = static_cast<uint64_t>((std::max)(int64_t{0}, *recording.elapsed_ms));
    WriteOptional(writer, "elapsedMs", elapsed_ms);
    WriteOptional(writer, "bytes", recording.bytes);
    WriteOptional(writer, "bitrateKbps", recording.bitrate_kbps);
    WriteOptional(writer, "droppedFrames", recording.dropped_frames);
    WriteOptional(writer, "repeatedFrames", recording.repeated_frames);
    WriteOptional(writer, "replayFillPermille", recording.replay_fill_permille);
    writer.Key("audioWarnings");
    writer.BeginArray();
    for (const auto& [bit, name] : {std::pair{CE_AUDIO_WARNING_OUTPUT_MISSING, "output_missing"},
                                    std::pair{CE_AUDIO_WARNING_MICROPHONE_MISSING, "microphone_missing"},
                                    std::pair{CE_AUDIO_WARNING_MICROPHONE_SILENT, "microphone_silent"}}) {
        if ((recording.audio_warnings & bit) != 0)
            writer.String(name);
    }
    writer.EndArray();
    writer.Key("path");
    writer.String(recording.path);
    writer.EndObject();
    writer.Key("output");
    writer.BeginObject();
    writer.Key("folder");
    writer.String(status.output_folder);
    WriteOptional(writer, "freeBytes", status.output_free_bytes);
    writer.EndObject();
    writer.Key("streaming");
    writer.BeginObject();
    writer.Key("available");
    writer.Bool(status.streaming_available);
    writer.EndObject();
    writer.Key("gpuSchedulingStuck");
    writer.Bool(status.gpu_scheduling_stuck);
    writer.Key("repair");
    writer.String(status.recording_repair == CE_RECORDING_REPAIR_RUNNING   ? "running"
                  : status.recording_repair == CE_RECORDING_REPAIR_WAITING ? "waiting"
                                                                           : "none");
    writer.Key("finalizing");
    writer.Unsigned(status.finalizing_count);
    writer.Key("revision");
    writer.Unsigned(status.settings_revision);
    writer.Key("target");
    TargetSnapshot target;
    if (have_runtime && runtime_.GetTarget(target)) {
        writer.BeginObject();
        writer.Key("pid");
        writer.Unsigned(target.pid);
        writer.Key("process");
        writer.String(target.process_name);
        writer.Key("profile");
        writer.String(target.profile_name);
        writer.Key("graphicsApi");
        writer.String(GraphicsApiName(target.graphics_api));
        writer.Key("frameGeneration");
        writer.String(FrameGenerationName(target.fg_kind));
        writer.Key("frameGenerationFactor");
        writer.Unsigned(target.fg_factor);
        writer.Key("fps");
        writer.Unsigned(target.fps_milli / 1000);
        writer.Key("injected");
        writer.Bool(target.injected);
        writer.Key("overlayVisible");
        writer.Bool(target.overlay_visible);
        writer.Key("benchmarkActive");
        writer.Bool(target.benchmark_active);
        writer.EndObject();
    } else {
        writer.Null();
    }
    writer.Key("health");
    writer.BeginArray();
    for (const HealthEntry& entry : status.health) {
        writer.BeginObject();
        writer.Key("id");
        writer.String(entry.id);
        writer.Key("ok");
        writer.Bool(entry.ok);
        writer.Key("label");
        writer.String(entry.label);
        writer.EndObject();
    }
    writer.EndArray();
    writer.EndObject();
    return writer.complete() ? writer.str() : std::string("{\"state\":\"failed\"}");
}

std::string WebUiRouter::BuildTargetJson(int64_t now_ms) const {
    (void)now_ms;
    TargetSnapshot target;
    JsonWriter writer(512);
    writer.BeginObject();
    writer.Key("target");
    if (runtime_.GetTarget(target)) {
        writer.BeginObject();
        writer.Key("pid");
        writer.Unsigned(target.pid);
        writer.Key("process");
        writer.String(target.process_name);
        writer.Key("profile");
        writer.String(target.profile_name);
        writer.Key("graphicsApi");
        writer.String(GraphicsApiName(target.graphics_api));
        writer.Key("frameGeneration");
        writer.String(FrameGenerationName(target.fg_kind));
        writer.Key("frameGenerationFactor");
        writer.Unsigned(target.fg_factor);
        writer.Key("fps");
        writer.Unsigned(target.fps_milli / 1000);
        writer.Key("injected");
        writer.Bool(target.injected);
        writer.Key("overlayVisible");
        writer.Bool(target.overlay_visible);
        writer.Key("benchmarkActive");
        writer.Bool(target.benchmark_active);
        writer.EndObject();
    } else {
        writer.Null();
    }
    writer.EndObject();
    return writer.complete() ? writer.str() : std::string("{\"target\":null}");
}

std::string WebUiRouter::BuildDevicesJson() const {
    const DeviceInventory devices = runtime_.EnumerateDevices();
    JsonWriter writer(4096);
    writer.BeginObject();
    writer.Key("monitors");
    writer.BeginArray();
    for (const MonitorEntry& mon : devices.monitors) {
        writer.BeginObject();
        writer.Key("id");
        writer.String(mon.id);
        writer.Key("name");
        writer.String(mon.name);
        writer.Key("width");
        writer.Integer(mon.width);
        writer.Key("height");
        writer.Integer(mon.height);
        writer.Key("primary");
        writer.Bool(mon.primary);
        writer.EndObject();
    }
    writer.EndArray();
    writer.Key("audio");
    writer.BeginArray();
    for (const AudioEndpointEntry& ep : devices.audio) {
        writer.BeginObject();
        writer.Key("id");
        writer.String(ep.id);
        writer.Key("name");
        writer.String(ep.name);
        writer.Key("kind");
        writer.String(ep.capture ? "capture" : "render");
        writer.Key("isDefault");
        writer.Bool(ep.is_default);
        writer.EndObject();
    }
    writer.EndArray();
    writer.Key("cameras");
    writer.BeginArray();
    for (const CameraEntry& cam : devices.cameras) {
        writer.BeginObject();
        writer.Key("id");
        writer.String(cam.id);
        writer.Key("name");
        writer.String(cam.name);
        writer.Key("isDefault");
        writer.Bool(cam.is_default);
        writer.EndObject();
    }
    writer.EndArray();
    writer.Key("encoders");
    writer.BeginArray();
    for (const EncoderEntry& enc : devices.encoders) {
        writer.BeginObject();
        writer.Key("id");
        writer.String(enc.id);
        writer.Key("name");
        writer.String(enc.name);
        writer.Key("codec");
        writer.String(enc.codec);
        writer.Key("hardware");
        writer.Bool(enc.hardware);
        writer.Key("available");
        writer.Bool(enc.available);
        writer.EndObject();
    }
    writer.EndArray();
    writer.EndObject();
    return writer.complete() ? writer.str() : std::string("{\"monitors\":[],\"audio\":[],\"cameras\":[],\"encoders\":[]}");
}

void WebUiRouter::ServeAsset(std::string_view path, bool immutable, HttpResponse& out) const {
    const AssetEntry* entry = assets_.Find(path);
    if (!entry) {
        WriteError(out, 404, "not_found", "This part of the page does not exist.");
        return;
    }
    out.status = 200;
    out.SetHeader("Content-Type", entry->content_type);
    if (!entry->etag.empty())
        out.SetHeader("ETag", "\"" + std::string(entry->etag) + "\"");
    ApplySecurityHeaders(out, /*cache_control_no_store=*/!immutable, immutable);
    out.body.assign(entry->bytes);
}

RouteOutcome WebUiRouter::Handle(const HttpRequest& request, const RouteContext& context, HttpResponse& out) {
    std::string_view path = request.path;
    if (path == "/" || path.empty()) {
        ServeAsset(kAssetIndexPath, false, out);
        return RouteOutcome::Handled;
    }
    if (!path.empty() && path.front() == '/')
        path.remove_prefix(1);
    if (path == "events") {
        // EventSource only ever sends GET. Any other method would otherwise hold a slot and count as a connected tab
        // for the idle rule while it receives nothing it can use.
        if (request.method != "GET") {
            WriteError(out, 405, "method_not_allowed", "This address only answers GET.");
            return RouteOutcome::Handled;
        }
        return RouteOutcome::EventStream;
    }
    if (path.rfind("api/", 0) == 0)
        return HandleApi(request, path, context, out);
    // Assets live under the page root; the API namespace is never shadowed by one.
    const bool asset = assets_.Find(path) != nullptr;
    if (!asset)
        return RouteOutcome::NotFound;
    // A content-hashed name is immutable for a year; the index document never is.
    const bool immutable = path != kAssetIndexPath && path.find('.') != std::string_view::npos;
    ServeAsset(path, immutable, out);
    return RouteOutcome::Handled;
}

RouteOutcome WebUiRouter::HandleApi(const HttpRequest& request, std::string_view path, const RouteContext& context,
                                    HttpResponse& out) {
    const bool get = request.method == "GET" || request.method == "HEAD";
    if (path == "api/v1/session") {
        if (!get) {
            WriteError(out, 405, "method_not_allowed", "This address only answers GET.");
            return RouteOutcome::Handled;
        }
        JsonWriter writer(256);
        writer.BeginObject();
        writer.Key("apiVersion");
        writer.String(context.api_version);
        writer.Key("appVersion");
        writer.String(context.app_version);
        writer.Key("csrf");
        writer.String(context.csrf_token);
        writer.EndObject();
        WriteJson(out, writer);
        return RouteOutcome::Handled;
    }
    if (path == "api/v1/status") {
        if (!get) {
            WriteError(out, 405, "method_not_allowed", "This address only answers GET.");
            return RouteOutcome::Handled;
        }
        out.status = 200;
        out.SetHeader("Content-Type", "application/json; charset=utf-8");
        out.body = BuildStatusJson(context.now_ms);
        return RouteOutcome::Handled;
    }
    if (path == "api/v1/target") {
        if (!get) {
            WriteError(out, 405, "method_not_allowed", "This address only answers GET.");
            return RouteOutcome::Handled;
        }
        out.status = 200;
        out.SetHeader("Content-Type", "application/json; charset=utf-8");
        out.body = BuildTargetJson(context.now_ms);
        return RouteOutcome::Handled;
    }
    if (path == "api/v1/devices") {
        if (!get) {
            WriteError(out, 405, "method_not_allowed", "This address only answers GET.");
            return RouteOutcome::Handled;
        }
        out.status = 200;
        out.SetHeader("Content-Type", "application/json; charset=utf-8");
        out.body = BuildDevicesJson();
        return RouteOutcome::Handled;
    }
    if (path == "api/v1/prefs")
        return HandlePreferences(request, out);
    constexpr std::string_view kCommandsPrefix = "api/v1/commands/";
    if (path.substr(0, kCommandsPrefix.size()) == kCommandsPrefix) {
        if (request.method != "POST") {
            WriteError(out, 405, "method_not_allowed", "This address only accepts POST.");
            return RouteOutcome::Handled;
        }
        return HandleCommands(request, path.substr(kCommandsPrefix.size()), out);
    }
    if (settings_.Handle(request, path, out))
        return RouteOutcome::Handled;
    if (overlay_.Handle(request, path, out))
        return RouteOutcome::Handled;
    if (camera_.Handle(request, path, out))
        return RouteOutcome::Handled;
    if (audio_.Handle(request, path, out))
        return RouteOutcome::Handled;
    if (hotkey_.Handle(request, path, out))
        return RouteOutcome::Handled;
    if (setup_.Handle(request, path, out))
        return RouteOutcome::Handled;
    if (games_.Handle(request, path, out))
        return RouteOutcome::Handled;
    if (media_.Handle(request, path, out))
        return RouteOutcome::Handled;
    if (benchmarks_.Handle(request, path, out))
        return RouteOutcome::Handled;
    if (diagnostics_.Handle(request, path, context, out))
        return RouteOutcome::Handled;
    if (thumbnail_.Handle(request, path, out))
        return RouteOutcome::Handled;
    if (library_.Handle(request, path, out))
        return RouteOutcome::Handled;
    WriteError(out, 404, "not_found", "This address does not exist.");
    return RouteOutcome::Handled;
}

RouteOutcome WebUiRouter::HandlePreferences(const HttpRequest& request, HttpResponse& out) {
    if (request.method == "GET" || request.method == "HEAD") {
        UiPreferences prefs;
        if (!preferences_.Load(prefs))
            prefs = UiPreferences{};
        out.status = 200;
        out.SetHeader("Content-Type", "application/json; charset=utf-8");
        out.body = SerializeUiPreferences(prefs);
        return RouteOutcome::Handled;
    }
    if (request.method != "PUT" && request.method != "POST") {
        WriteError(out, 405, "method_not_allowed", "This address only answers GET and PUT.");
        return RouteOutcome::Handled;
    }
    // Merge, do not replace: the page sends only the keys it changed, and a second tab must not wipe the first
    // tab's sidebar or page just because it toggled the theme.
    UiPreferences updated;
    bool valid = true;
    const bool saved = preferences_.Update([&](UiPreferences& prefs) {
        if (!MergeUiPreferences(request.body, prefs, valid) || !valid)
            return false;
        updated = prefs;
        return true;
    });
    if (!valid) {
        // An unknown value is refused, not silently replaced by the default: the page keeps what the user picked.
        WriteError(out, 400, "invalid_prefs", "Those settings could not be read.");
        return RouteOutcome::Handled;
    }
    if (!saved) {
        WriteError(out, 500, "prefs_write_failed", "The change could not be saved.");
        return RouteOutcome::Handled;
    }
    out.status = 200;
    out.SetHeader("Content-Type", "application/json; charset=utf-8");
    out.body = SerializeUiPreferences(updated);
    return RouteOutcome::Handled;
}

RouteOutcome WebUiRouter::HandleCommands(const HttpRequest& request, std::string_view name, HttpResponse& out) {
    JsonValue body;
    if (!request.body.empty()) {
        const JsonParseResult parsed = ParseJson(request.body, body, JsonLimits{});
        if (!parsed.ok()) {
            WriteError(out, 400, "invalid_body", "The request body was not valid JSON.");
            return RouteOutcome::Handled;
        }
    }
    std::string mode_text;
    if (const JsonValue* mode = body.Member("mode"))
        mode_text = mode->text;
    CommandResult result;
    if (name == "recording/start") {
        const RecordingMode mode = mode_text.empty() ? RecordingMode::Video : ParseMode(mode_text);
        if (mode == RecordingMode::None) {
            WriteError(out, 400, "invalid_mode", "Choose video, stream, replay buffer or audio.");
            return RouteOutcome::Handled;
        }
        result = runtime_.StartRecording(mode);
    } else if (name == "recording/stop") {
        result = runtime_.StopRecording();
    } else if (name == "recording/toggle") {
        const RecordingMode mode = mode_text.empty() ? RecordingMode::Video : ParseMode(mode_text);
        if (mode == RecordingMode::None) {
            WriteError(out, 400, "invalid_mode", "Choose video, stream, replay buffer or audio.");
            return RouteOutcome::Handled;
        }
        result = runtime_.ToggleRecording(mode);
    } else if (name == "replay/save") {
        result = runtime_.SaveReplay();
    } else if (name == "screenshot") {
        result = runtime_.TakeScreenshot();
    } else if (name == "overlay/toggle") {
        result = runtime_.ToggleOverlay();
    } else if (name == "benchmark/toggle") {
        result = runtime_.ToggleBenchmark();
    } else if (name == "target/launch") {
        std::string command;
        if (const JsonValue* value = body.Member("command"))
            command = value->text;
        if (command.empty()) {
            WriteError(out, 400, "invalid_command", "Enter a program or a link to launch.");
            return RouteOutcome::Handled;
        }
        result = runtime_.LaunchTarget(command);
    } else if (name == "config/open") {
        result = runtime_.OpenSettingsFile();
    } else {
        WriteError(out, 404, "unknown_command", "That action does not exist.");
        return RouteOutcome::Handled;
    }
    switch (result.outcome) {
        case CommandOutcome::Accepted: {
            JsonWriter writer(64);
            writer.BeginObject();
            writer.Key("request");
            writer.Unsigned(result.request);
            // A launch the desktop-user agent performed completes in another process, so it has no ce_request_t and
            // carries the started program instead (webui_launch.h). Every other command's answer is unchanged.
            if (result.process_id != 0) {
                writer.Key("pid");
                writer.Unsigned(result.process_id);
            }
            if (!result.path.empty()) {
                writer.Key("path");
                writer.String(result.path);
            }
            writer.EndObject();
            WriteJson(out, writer);
            break;
        }
        case CommandOutcome::Rejected:
            WriteError(out, 409, "rejected",
                       result.message.empty() ? "Capture Engine cannot do that right now." : result.message);
            break;
        case CommandOutcome::Unavailable:
            // The facade knows why (a launch that needs the desktop-user agent, an action this build lacks); the page
            // shows that sentence.
            WriteError(out, 501, "unavailable",
                       result.message.empty() ? "This action is not available in this build." : result.message);
            break;
    }
    return RouteOutcome::Handled;
}

}  // namespace ce::frontend::webui
