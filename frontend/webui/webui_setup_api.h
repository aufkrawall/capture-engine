// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The platform setup's wire contract: what the tray menu's setup items do (autostart, administrator rights, the
// elevation service, the PawnIO driver), for the Settings page and the first-run wizard. The routes are
// webui_setup_routes.cpp, the page js/platform_setup.js.
//
//  GET /api/v1/setup
//      {"autostart":true,"launchElevated":false,"processElevated":false,
//       "elevationService":{"state":"absent|installed|running|unknown","enabled":false},
//       "sensorDriver":{"installed":true}}
//      Read from Windows for each request (service manager, task scheduler, driver store), so it is the state after
//      whatever just finished. `enabled` is the tray's own checkmark: the preference is on and the service registered.
//      -> 503 unavailable when the runtime cannot say.
//
//  POST /api/v1/setup  {"action":"<one of kActions>"}
//      {"request":N}: admitted. The action runs outside the page, may show a permission window, and ends with the
//      `command` event of that request (webui_events.h): ok, canceled (the person declined), or why it failed.
//      -> 400 invalid_action; 409 rejected (the runtime is not ready); 501 unavailable.
//
// The actions are this closed list and carry no argument: a page can never name a program, a path or a driver.

#include <cstddef>
#include <string_view>

#include "frontend/webui/webui_runtime_facade.h"

namespace ce::frontend::webui::setup_api {

constexpr std::string_view kSetupPath = "/api/v1/setup";
constexpr size_t kMaxBodyBytes = 256;
constexpr std::string_view kInvalidActionCode = "invalid_action";
constexpr std::string_view kUnavailableCode = "unavailable";

struct ActionName {
    std::string_view name;
    SetupAction action;
};

constexpr ActionName kActions[] = {
    {"autostart_on", SetupAction::AutostartOn},
    {"autostart_off", SetupAction::AutostartOff},
    {"launch_elevated_on", SetupAction::LaunchElevatedOn},
    {"launch_elevated_off", SetupAction::LaunchElevatedOff},
    {"elevation_service_install", SetupAction::ElevationServiceInstall},
    {"elevation_service_remove", SetupAction::ElevationServiceRemove},
    {"sensor_driver_install", SetupAction::SensorDriverInstall},
    {"sensor_driver_uninstall", SetupAction::SensorDriverUninstall},
};

}  // namespace ce::frontend::webui::setup_api
