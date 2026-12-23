// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/webui/webui_setup_routes.h"

#include "frontend/webui/webui_json.h"
#include "frontend/webui/webui_router.h"
#include "frontend/webui/webui_setup_api.h"

#include <string>

namespace ce::frontend::webui {
namespace {

void WriteAnswer(HttpResponse& out, const JsonWriter& writer) {
    if (!writer.complete()) {
        WebUiRouter::WriteError(out, 500, "internal", "The server could not build the answer.");
        return;
    }
    out.status = 200;
    out.SetHeader("Content-Type", "application/json; charset=utf-8");
    out.body = writer.str();
}

const char* ServiceStateName(ElevationServiceState state) {
    switch (state) {
        case ElevationServiceState::Absent:
            return "absent";
        case ElevationServiceState::Installed:
            return "installed";
        case ElevationServiceState::Running:
            return "running";
        case ElevationServiceState::Unknown:
            break;
    }
    return "unknown";
}

// The action a request names, or null when it names none of them.
const setup_api::ActionName* ReadAction(const HttpRequest& request) {
    if (request.body.size() > setup_api::kMaxBodyBytes)
        return nullptr;
    JsonLimits limits;
    limits.max_bytes = setup_api::kMaxBodyBytes;
    limits.max_depth = 2;
    limits.max_values = 8;
    JsonValue body;
    std::string name;
    if (!ParseJson(request.body, body, limits).ok() || body.kind != JsonKind::Object || !body.GetString("action", name))
        return nullptr;
    for (const setup_api::ActionName& candidate : setup_api::kActions) {
        if (candidate.name == name)
            return &candidate;
    }
    return nullptr;
}

}  // namespace

WebUiSetupRoutes::WebUiSetupRoutes(RuntimeFacade& runtime) : runtime_(runtime) {}

bool WebUiSetupRoutes::Handle(const HttpRequest& request, std::string_view path, HttpResponse& out) {
    if (!path.empty() && path.front() == '/')
        path.remove_prefix(1);
    if (path != setup_api::kSetupPath.substr(1))
        return false;
    if (request.method == "GET" || request.method == "HEAD")
        HandleRead(out);
    else if (request.method == "POST")
        HandleAction(request, out);
    else
        WebUiRouter::WriteError(out, 405, "method_not_allowed", "This address only answers GET and POST.");
    return true;
}

void WebUiSetupRoutes::HandleRead(HttpResponse& out) {
    SetupSnapshot setup;
    if (!runtime_.ReadPlatformSetup(setup)) {
        WebUiRouter::WriteError(out, 503, setup_api::kUnavailableCode,
                                "Capture Engine could not read how it is set up in Windows.");
        return;
    }
    const bool registered = setup.elevation_service == ElevationServiceState::Installed ||
                            setup.elevation_service == ElevationServiceState::Running;
    JsonWriter writer(256);
    writer.BeginObject();
    writer.Key("autostart");
    writer.Bool(setup.autostart);
    writer.Key("launchElevated");
    writer.Bool(setup.launch_elevated);
    writer.Key("processElevated");
    writer.Bool(setup.process_elevated);
    writer.Key("elevationService");
    writer.BeginObject();
    writer.Key("state");
    writer.String(ServiceStateName(setup.elevation_service));
    writer.Key("enabled");
    writer.Bool(registered && setup.elevation_service_preferred);
    writer.EndObject();
    writer.Key("sensorDriver");
    writer.BeginObject();
    writer.Key("installed");
    writer.Bool(setup.sensor_driver_installed);
    writer.EndObject();
    writer.EndObject();
    WriteAnswer(out, writer);
}

void WebUiSetupRoutes::HandleAction(const HttpRequest& request, HttpResponse& out) {
    const setup_api::ActionName* named = ReadAction(request);
    if (!named) {
        WebUiRouter::WriteError(out, 400, setup_api::kInvalidActionCode, "That setup step does not exist.");
        return;
    }
    const CommandResult result = runtime_.RequestPlatformSetup(named->action);
    switch (result.outcome) {
        case CommandOutcome::Accepted: {
            JsonWriter writer(64);
            writer.BeginObject();
            writer.Key("request");
            writer.Unsigned(result.request);
            writer.EndObject();
            WriteAnswer(out, writer);
            return;
        }
        case CommandOutcome::Rejected:
            WebUiRouter::WriteError(out, 409, "rejected",
                                    result.message.empty() ? "Capture Engine cannot do that right now." : result.message);
            return;
        case CommandOutcome::Unavailable:
            WebUiRouter::WriteError(out, 501, setup_api::kUnavailableCode,
                                    result.message.empty() ? "This action is not available in this build."
                                                           : result.message);
            return;
    }
}

}  // namespace ce::frontend::webui
