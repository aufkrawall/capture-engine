// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The platform setup of the browser fixture (tests/test_webui_fixture_server.cpp): the state Windows would hold and an
// answer for each action, so a browser step drives js/platform_setup.js without a driver, a service or a permission
// window. Three actions end the ways a real one can: removing the elevation service is declined, administrator
// privileges fail with a Windows error, and everything else changes the state.

#include "frontend/webui/webui_runtime_facade.h"

#include <atomic>
#include <mutex>

namespace ce::test_webui_setup {

class ScriptedSetup : public ce::frontend::webui::RuntimeFacade {
public:
    bool ReadPlatformSetup(ce::frontend::webui::SetupSnapshot& out) override {
        std::lock_guard<std::mutex> lock(setup_mutex_);
        out = setup_;
        return true;
    }

    ce::frontend::webui::CommandResult RequestPlatformSetup(ce::frontend::webui::SetupAction action) override {
        using ce::frontend::webui::SetupAction;
        ce::frontend::webui::RuntimeEvent done;
        done.kind = ce::frontend::webui::RuntimeEventKind::CommandCompleted;
        done.request = ++setup_request_;
        {
            std::lock_guard<std::mutex> lock(setup_mutex_);
            switch (action) {
                case SetupAction::AutostartOn:
                case SetupAction::AutostartOff:
                    setup_.autostart = action == SetupAction::AutostartOn;
                    break;
                case SetupAction::SensorDriverInstall:
                case SetupAction::SensorDriverUninstall:
                    setup_.sensor_driver_installed = action == SetupAction::SensorDriverInstall;
                    break;
                case SetupAction::ElevationServiceInstall:
                    break;
                case SetupAction::ElevationServiceRemove:
                    done.ok = false;
                    done.canceled = true;
                    done.message = "Windows error 1223";
                    break;
                case SetupAction::LaunchElevatedOn:
                case SetupAction::LaunchElevatedOff:
                    done.ok = false;
                    done.message = "Windows error 5";
                    break;
            }
        }
        ce::frontend::webui::CommandResult result;
        result.outcome = ce::frontend::webui::CommandOutcome::Accepted;
        result.request = done.request;
        QueueRuntimeEvent(done);
        return result;
    }

private:
    static ce::frontend::webui::SetupSnapshot InitialSetup() {
        ce::frontend::webui::SetupSnapshot setup;
        setup.elevation_service = ce::frontend::webui::ElevationServiceState::Running;
        setup.elevation_service_preferred = true;
        return setup;
    }

    std::mutex setup_mutex_;
    ce::frontend::webui::SetupSnapshot setup_ = InitialSetup();
    // Far from the ids the fixture gives its other commands, so a page never takes one's end for the other's.
    std::atomic<uint64_t> setup_request_{900000};
};

}  // namespace ce::test_webui_setup
