// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The Home page's "Setup health" list (llm-wiki/webui-plan.md section 10), decided from facts the runtime reports:
// which helpers run (ce_status_info_t.helpers_ready) and the platform setup (ce_setup_get_status). Pure and
// socket-free, so every row is unit tested.
//
// A row is amber only for something that is wrong or asked for and missing: the game-detection helper not running,
// a CPU sensor driver the settings want, an elevation service that is turned on but absent. Optional features that
// are off are not listed at all. The media helper is not listed: it runs only while recording, so its absence when
// idle is normal (the old "Capture services starting" row stayed amber forever).

#include <cstdint>
#include <vector>

#include "frontend/webui/webui_runtime_facade.h"

namespace ce::frontend::webui {

struct HealthFacts {
    uint32_t helpers_ready = 0;  // CE_HELPER_* bits
    bool runtime_ready = false;  // CE_RUNTIME_READY: before it, helpers are still starting
    bool setup_known = false;    // ce_setup_get_status answered
    bool sensor_driver_installed = false;
    bool sensor_driver_offer = false;  // the settings want the driver, it is absent and not declined
    int32_t elevation_service_state = -1;  // 0 absent, 1 installed, 2 running, -1 unknown
    bool elevation_service_preferred = false;
    bool client_autostart = false;
};

std::vector<HealthEntry> DescribeHealth(const HealthFacts& facts);

}  // namespace ce::frontend::webui
