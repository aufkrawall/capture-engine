// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/webui/webui_health.h"

#include "include/cengine/cengine.h"

namespace ce::frontend::webui {

std::vector<HealthEntry> DescribeHealth(const HealthFacts& facts) {
    std::vector<HealthEntry> rows;
    const bool inject = (facts.helpers_ready & CE_HELPER_INJECT) != 0;
    if (inject) {
        rows.push_back({"game_detection", true, "Game detection running"});
    } else {
        rows.push_back({"game_detection", false,
                        facts.runtime_ready ? "Game detection is not running" : "Game detection starting"});
    }
    if ((facts.helpers_ready & CE_HELPER_SENSORS) != 0)
        rows.push_back({"sensors", true, "Hardware sensors running"});
    if (!facts.setup_known)
        return rows;
    if (facts.sensor_driver_installed) {
        rows.push_back({"sensor_driver", true, "CPU sensor driver installed"});
    } else if (facts.sensor_driver_offer) {
        rows.push_back(
            {"sensor_driver", false, "CPU sensor driver not installed: CPU temperature and power stay empty"});
    }
    if (facts.elevation_service_state == 2) {
        rows.push_back({"elevation_service", true, "Elevation service running"});
    } else if (facts.elevation_service_state == 1) {
        rows.push_back({"elevation_service", true, "Elevation service installed"});
    } else if (facts.elevation_service_preferred) {
        rows.push_back({"elevation_service", false,
                        facts.elevation_service_state == 0 ? "Elevation service is turned on but not installed"
                                                           : "Elevation service state unknown"});
    }
    if (facts.client_autostart)
        rows.push_back({"autostart", true, "Starts with Windows"});
    return rows;
}

}  // namespace ce::frontend::webui
