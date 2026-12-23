// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The platform setup address (frontend/webui/webui_setup_routes.cpp): the document it answers, the closed list of
// actions, and that the layout, the router and the page name the same things. No socket and no runtime.
#include "frontend/webui/webui_setup_routes.h"

#include "frontend/webui/webui_layout.h"
#include "frontend/webui/webui_prefs.h"
#include "frontend/webui/webui_router.h"
#include "frontend/webui/webui_setup_api.h"
#include "tests/webui_fakes.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "source_fragment_reader.h"

namespace {

using ce::frontend::webui::CommandOutcome;
using ce::frontend::webui::ElevationServiceState;
using ce::frontend::webui::HttpRequest;
using ce::frontend::webui::HttpResponse;
using ce::frontend::webui::SetupAction;
using ce::frontend::webui::WebUiSetupRoutes;
using ce::frontend::webui::testing::FakeRuntime;
namespace setup_api = ce::frontend::webui::setup_api;

HttpResponse Ask(FakeRuntime& runtime, std::string method, std::string body = {}) {
    HttpRequest request;
    request.method = std::move(method);
    request.path = std::string(setup_api::kSetupPath);
    request.body = std::move(body);
    HttpResponse out;
    WebUiSetupRoutes routes(runtime);
    EXPECT_TRUE(routes.Handle(request, request.path, out));
    return out;
}

TEST(WebUiSetupRoutes, AnswersWhatWindowsHolds) {
    FakeRuntime runtime;
    runtime.setup.autostart = true;
    runtime.setup.process_elevated = true;
    runtime.setup.elevation_service = ElevationServiceState::Installed;
    runtime.setup.elevation_service_preferred = true;
    runtime.setup.sensor_driver_installed = true;
    const HttpResponse answer = Ask(runtime, "GET");
    EXPECT_EQ(answer.status, 200);
    EXPECT_EQ(answer.body,
              "{\"autostart\":true,\"launchElevated\":false,\"processElevated\":true,"
              "\"elevationService\":{\"state\":\"installed\",\"enabled\":true},\"sensorDriver\":{\"installed\":true}}");
}

// The tray's own rule: a preference for a service that is not there is no checkmark, and neither is a service nobody
// asked for.
TEST(WebUiSetupRoutes, TheServiceIsEnabledOnlyWhenWantedAndRegistered) {
    FakeRuntime runtime;
    const auto enabled = [&runtime](ElevationServiceState state, bool preferred) {
        runtime.setup.elevation_service = state;
        runtime.setup.elevation_service_preferred = preferred;
        return Ask(runtime, "GET").body.find("\"enabled\":true") != std::string::npos;
    };
    EXPECT_TRUE(enabled(ElevationServiceState::Running, true));
    EXPECT_FALSE(enabled(ElevationServiceState::Running, false));
    EXPECT_FALSE(enabled(ElevationServiceState::Absent, true));
    EXPECT_FALSE(enabled(ElevationServiceState::Unknown, true));
}

TEST(WebUiSetupRoutes, AnUnreadableSetupIsNoEmptySetup) {
    FakeRuntime runtime;
    runtime.setup_known = false;
    EXPECT_EQ(Ask(runtime, "GET").status, 503);
}

TEST(WebUiSetupRoutes, EveryActionReachesTheRuntimeAsItself) {
    FakeRuntime runtime;
    std::vector<SetupAction> expected;
    for (const setup_api::ActionName& named : setup_api::kActions) {
        const HttpResponse answer = Ask(runtime, "POST", "{\"action\":\"" + std::string(named.name) + "\"}");
        EXPECT_EQ(answer.status, 200) << named.name;
        EXPECT_EQ(answer.body, "{\"request\":18}") << named.name;
        expected.push_back(named.action);
    }
    EXPECT_EQ(runtime.setup_actions, expected);
}

TEST(WebUiSetupRoutes, NothingButAKnownActionStartsAnything) {
    FakeRuntime runtime;
    for (const std::string& body :
         {std::string(), std::string("{}"), std::string("{\"action\":1}"), std::string("[\"autostart_on\"]"),
          std::string("{\"action\":\"autostart\"}"), std::string("{\"action\":\"AUTOSTART_ON\"}"),
          "{\"action\":\"autostart_on\",\"pad\":\"" + std::string(setup_api::kMaxBodyBytes, 'x') + "\"}"})
        EXPECT_EQ(Ask(runtime, "POST", body).status, 400) << body;
    EXPECT_EQ(Ask(runtime, "PUT", "{\"action\":\"autostart_on\"}").status, 405);
    EXPECT_TRUE(runtime.setup_actions.empty());
}

TEST(WebUiSetupRoutes, ARefusalCarriesTheRuntimesWords) {
    FakeRuntime runtime;
    runtime.setup_result.outcome = CommandOutcome::Rejected;
    runtime.setup_result.message = "not ready";
    const HttpResponse refused = Ask(runtime, "POST", "{\"action\":\"autostart_on\"}");
    EXPECT_EQ(refused.status, 409);
    EXPECT_NE(refused.body.find("not ready"), std::string::npos);
    runtime.setup_result = {};
    EXPECT_EQ(Ask(runtime, "POST", "{\"action\":\"autostart_on\"}").status, 501);
}

TEST(WebUiSetupRoutes, TheRouterServesIt) {
    FakeRuntime runtime;
    ce::frontend::webui::AssetBundle assets;
    ce::frontend::webui::MemoryPreferencesStore preferences;
    ce::frontend::webui::WebUiRouter router(runtime, assets, preferences);
    HttpRequest request;
    request.method = "GET";
    request.path = std::string(setup_api::kSetupPath);
    HttpResponse out;
    router.Handle(request, ce::frontend::webui::RouteContext{}, out);
    EXPECT_EQ(out.status, 200);
}

// The page spells the route and the actions itself, so a rename has to reach both sides.
TEST(WebUiSetupRoutes, ThePageNamesEveryActionAndTheLayoutPlacesTheCard) {
    const auto read = [](const char* relative) {
        return ce::test_source::ReadFile(std::filesystem::current_path() / relative);
    };
    const std::string page = read("frontend/webui/assets/js/platform_setup.js");
    EXPECT_NE(page.find("'" + std::string(setup_api::kSetupPath.substr(1)) + "'"), std::string::npos);
    for (const setup_api::ActionName& named : setup_api::kActions)
        EXPECT_NE(page.find("'" + std::string(named.name) + "'"), std::string::npos) << named.name;
    EXPECT_TRUE(ce::frontend::webui::IsPageSource("platform_setup"));
    EXPECT_FALSE(ce::frontend::webui::PageSourceNamesRows("platform_setup"));
    EXPECT_NE(read("frontend/webui/assets/layout/settings_layout.json").find("\"source\": \"platform_setup\""),
              std::string::npos);
}

}  // namespace
