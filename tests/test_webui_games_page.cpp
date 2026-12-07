// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The Games contract and the shipped page: the envelope of each address, the router wiring, the module the shell
// mounts instead of the placeholder, and the assumptions that module rests on. The fixture lives in
// tests/webui_games_test.h.
#include "frontend/webui/webui_games_routes.h"

#include "frontend/agent/agent_link.h"
#include "frontend/agent/discovery_markers.h"
#include "frontend/webui/webui_games_api.h"
#include "frontend/webui/webui_http.h"
#include "frontend/webui/webui_json.h"
#include "frontend/webui/webui_prefs.h"
#include "frontend/webui/webui_router.h"
#include "tests/webui_fakes.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "source_fragment_reader.h"

#include "tests/webui_games_test.h"

using namespace ce::frontend::webui::games_test;

// ---- the envelope --------------------------------------------------------------------------------------------

TEST(WebUiGamesRoutes, EveryAddressAnswersOnlyItsOwnMethod) {
    Fixture fixture;
    fixture.WithProfiles({});
    fixture.agent.Succeed(AgentOp::DiscoverGames, {0, 0, 0, 0, 0, 0}, {});
    EXPECT_EQ(fixture.Post(games_api::kListPath).status, 405);
    EXPECT_EQ(ErrorCode(fixture.Post(games_api::kListPath)), "method_not_allowed");
    EXPECT_EQ(fixture.Get(games_api::kRescanPath).status, 405);
    EXPECT_EQ(fixture.Get(games_api::kChoosePath).status, 405);
    EXPECT_EQ(fixture.Get(games_api::kAddPath).status, 405);
    // A HEAD reads the listing like a GET and the serializer drops the body, as the camera route does.
    EXPECT_EQ(fixture.Exchange(Request("HEAD", games_api::kListPath)).status, 200);
    EXPECT_EQ(fixture.Calls(AgentOp::DiscoverGames), 1u) << "only the HEAD read the scan";
}

TEST(WebUiGamesRoutes, AnAddressBesideThePageIsNotOurs) {
    Fixture fixture;
    HttpResponse response;
    EXPECT_FALSE(fixture.routes.Handle(Request("GET", "api/v1/gamess"), "api/v1/gamess", response));
    EXPECT_FALSE(fixture.routes.Handle(Request("GET", "api/v1/games/near"), "api/v1/games/near", response));
    EXPECT_FALSE(fixture.routes.Handle(Request("GET", "api/v1/camera/preview"), "api/v1/camera/preview", response));
}

TEST(WebUiGamesRoutes, TheRouterServesTheGamesPaths) {
    FakeRuntime runtime;
    FakeAgent agent;
    runtime.agent = &agent;
    agent.Succeed(AgentOp::DiscoverGames, {0, 0, 0, 0, 0, 0}, {});
    MemoryPreferencesStore preferences;
    AssetBundle assets;
    std::string error;
    ASSERT_TRUE(assets.Parse(PackBundleForTest({{"index.html", "<html></html>"}}), error)) << error;
    WebUiRouter router(runtime, assets, preferences);
    RouteContext context;
    context.api_version = "2.3";

    HttpResponse served;
    EXPECT_EQ(router.Handle(Request("GET", games_api::kListPath), context, served), RouteOutcome::Handled);
    EXPECT_EQ(served.status, 200);
    HttpResponse unknown;
    EXPECT_EQ(router.Handle(Request("GET", "/api/v1/gamesx"), context, unknown), RouteOutcome::Handled);
    EXPECT_EQ(unknown.status, 404);
}

// ---- the assumptions the page rests on ------------------------------------------------------------------------

TEST(WebUiGamesRoutes, NoMarkerNameIsInBothHalvesOfTheTable) {
    // The posture sentence asks the table without knowing whether the walk met a file or a folder (the wire's record
    // carries only the name), so a name in both halves would make the sentence depend on the order the two asks happen
    // in.
    size_t count = 0;
    const ce::frontend::agent::AntiCheatMarker* markers = ce::frontend::agent::AntiCheatMarkers(count);
    ASSERT_GT(count, 0u);
    for (size_t left = 0; left < count; ++left) {
        for (size_t right = 0; right < count; ++right) {
            if (left == right || markers[left].directory == markers[right].directory)
                continue;
            EXPECT_NE(std::wstring(markers[left].name), std::wstring(markers[right].name))
                << "one name is both a file and a folder entry";
        }
    }
}

TEST(WebUiGamesRoutes, ThePageModuleNamesEveryPathTheContractDeclares) {
    const std::string header = ReadRepositoryFile(kWireHeaderPath);
    ASSERT_FALSE(header.empty()) << "the wire header is missing at " << kWireHeaderPath;
    const std::string page = ReadRepositoryFile(kPagePath);
    ASSERT_FALSE(page.empty()) << "the Games page is missing at " << kPagePath;
    const char* names[] = {"kListPath", "kRescanPath", "kChoosePath", "kAddPath"};
    for (const char* name : names) {
        const std::string declaration = std::string(name) + " = \"";
        const size_t start = header.find(declaration);
        ASSERT_NE(start, std::string::npos) << "the contract does not declare " << name;
        const size_t value_begin = start + declaration.size();
        const size_t value_end = header.find('"', value_begin);
        ASSERT_NE(value_end, std::string::npos);
        std::string path = header.substr(value_begin, value_end - value_begin);
        ASSERT_FALSE(path.empty());
        if (path.front() == '/')
            path.erase(0, 1);
        EXPECT_NE(page.find(path), std::string::npos) << "the page does not ask for " << path;
    }
    // The page is a page module the shell mounts, not a card source and not a placeholder.
    EXPECT_NE(page.find("ce.games = {"), std::string::npos) << "the module exports nothing the shell can mount";
    EXPECT_NE(page.find("mount: mount"), std::string::npos) << "the module has no mount";
    EXPECT_NE(page.find("textContent"), std::string::npos)
        << "every string on the page goes through the one text sink (js/dom.js)";
}

TEST(WebUiGamesRoutes, TheShellMountsTheGamesPageInsteadOfItsPlaceholder) {
    const std::string shell = ReadRepositoryFile(kShellPath);
    ASSERT_FALSE(shell.empty()) << "the shell is missing at " << kShellPath;
    EXPECT_NE(shell.find("ce.games"), std::string::npos) << "boot.js mounts no Games page";
    EXPECT_EQ(shell.find("Game profiles cannot be edited here yet"), std::string::npos)
        << "the placeholder sentence is still in the shell";
    const std::string index = ReadRepositoryFile(kIndexPath);
    ASSERT_FALSE(index.empty()) << "the index document is missing at " << kIndexPath;
    EXPECT_NE(index.find("js/games.js"), std::string::npos) << "the page module is never loaded";
}
