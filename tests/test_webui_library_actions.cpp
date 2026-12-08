// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The Library page's writing half (frontend/webui/webui_library_actions.cpp) and the two things it rests on: the four
// mutations ask the agent for exactly the paths the settings folder and the validated name make, and the shell loads a
// page that speaks the contract of webui_library_api.h. The listing, the probe and the picture read are
// tests/test_webui_library_routes.cpp's.
#include "tests/webui_library_fixture.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "frontend/webui/webui_prefs.h"
#include "frontend/webui/webui_router.h"
#include "source_fragment_reader.h"

namespace {

using ce::frontend::agent::AgentOp;
using ce::frontend::agent::AgentStatus;
using ce::test_webui_library::ErrorCode;
using ce::test_webui_library::ErrorMessage;
using ce::test_webui_library::IntOf;
using ce::test_webui_library::kRecording;
using ce::test_webui_library::kReplay;
using ce::test_webui_library::kScreenshot;
using ce::test_webui_library::LibraryFixture;
using ce::test_webui_library::ParseBody;
using ce::test_webui_library::Request;
using ce::test_webui_library::TextOf;
namespace library_api = ce::frontend::webui::library_api;

constexpr const char* kRenameRoute = "api/v1/library/rename";
constexpr const char* kRecycleRoute = "api/v1/library/recycle";
constexpr const char* kRevealRoute = "api/v1/library/reveal";
constexpr const char* kOpenRoute = "api/v1/library/open";
constexpr const char* kListRoute = "api/v1/library";

std::string ReadRepositoryFile(const char* relative) {
    return ce::test_source::ReadFile(std::filesystem::current_path() / relative);
}

// One body of a mutation: no escaping is needed for a file name, so the text is written as a page sends it.
std::string Body(std::string_view folder, std::string_view name, std::string_view to = {}) {
    std::string body = "{\"folder\":\"" + std::string(folder) + "\",\"name\":\"" + std::string(name) + "\"";
    if (!to.empty())
        body += ",\"to\":\"" + std::string(to) + "\"";
    return body + "}";
}

// ---- the four mutations --------------------------------------------------------------------------------------

TEST_F(LibraryFixture, RenameJoinsTheSettingsFolderAndAnswersTheNameTheAgentMoved) {
    const auto response = Post(kRenameRoute, Body("recordings", kRecording, "opening.mp4"));
    ASSERT_EQ(response.status, 200) << response.body;
    EXPECT_EQ(TextOf(ParseBody(response), "name"), "opening.mp4");
    const auto* rename = agent.LastRequest(AgentOp::Rename);
    ASSERT_NE(rename, nullptr);
    EXPECT_TRUE(rename->fields.empty());
    ASSERT_EQ(rename->strings.size(), 2u);
    EXPECT_EQ(rename->strings[0], Folder("Videos") + "\\" + kRecording);
    EXPECT_EQ(rename->strings[1], Folder("Videos") + "\\opening.mp4");
}

TEST_F(LibraryFixture, AMutationRefusesWhatItWouldJoinWithoutAskingTheAgent) {
    const std::vector<std::string> bodies = {
        // no folder member, a folder that is a path, a word this build does not know, the same word in another case
        std::string("{\"name\":\"") + kRecording + "\",\"to\":\"a.mp4\"}",
        std::string("{\"folder\":\"C:\\\\Videos\",\"name\":\"") + kRecording + "\",\"to\":\"a.mp4\"}",
        Body("videos", kRecording, "a.mp4"),
        Body("Recordings", kRecording, "a.mp4"),
        // a name that is a path, a name that climbs, a name ending in a dot or a space, a name with no extension
        Body("recordings", "..\\capture.mp4", "a.mp4"),
        Body("recordings", "..", "a.mp4"),
        Body("recordings", "capture.mp4 ", "a.mp4"),
        Body("recordings", "capture", "a.mp4"),
        // an extension this page does not list, a rename that changes the extension, a rename with no target
        Body("recordings", "capture.exe", "a.mp4"),
        Body("recordings", "capture.mp4", "capture.txt"),
        std::string("{\"folder\":\"recordings\",\"name\":\"") + kRecording + "\"}",
        "not json",
    };
    for (const std::string& body : bodies) {
        const auto response = Post(kRenameRoute, body);
        EXPECT_EQ(response.status, 400) << body;
        const std::string code = ErrorCode(response);
        EXPECT_TRUE(code == "invalid_name" || code == "invalid_body") << body << " answered " << code;
    }
    EXPECT_TRUE(agent.requests.empty()) << "a refused request was joined and sent";
}

TEST_F(LibraryFixture, RecycleAnswersTheBytesAndRevealTheName) {
    auto response = Post(kRecycleRoute, Body("screenshots", kScreenshot));
    ASSERT_EQ(response.status, 200) << response.body;
    EXPECT_EQ(IntOf(ParseBody(response), "size"), agent.recycle_size);
    const auto* recycle = agent.LastRequest(AgentOp::Recycle);
    ASSERT_NE(recycle, nullptr);
    EXPECT_EQ(recycle->strings.at(0), Folder("Pictures") + "\\" + kScreenshot);

    response = Post(kRevealRoute, Body("replays", kReplay));
    ASSERT_EQ(response.status, 200);
    EXPECT_EQ(TextOf(ParseBody(response), "name"), kReplay);
    const auto* reveal = agent.LastRequest(AgentOp::Reveal);
    ASSERT_NE(reveal, nullptr);
    EXPECT_EQ(reveal->strings.at(0), Folder("Replays") + "\\" + kReplay);
}

TEST_F(LibraryFixture, OpenAsksForTheJoinedPathAndAnswersTheName) {
    const auto response = Post(kOpenRoute, Body("recordings", kRecording));
    ASSERT_EQ(response.status, 200) << response.body;
    // The answer names the file the page already shows, never the folder the route joined.
    EXPECT_EQ(TextOf(ParseBody(response), "name"), kRecording);
    const auto* open = agent.LastRequest(AgentOp::OpenExternal);
    ASSERT_NE(open, nullptr);
    EXPECT_TRUE(open->fields.empty());
    ASSERT_EQ(open->strings.size(), 1u);
    EXPECT_EQ(open->strings[0], Folder("Videos") + "\\" + kRecording);
}

TEST_F(LibraryFixture, OpenIsItsOwnAddressAndNotReveals) {
    // The two are different ops behind different addresses: a press of one must never reach the other, which is the
    // whole reason this row exists beside the reveal one above.
    EXPECT_EQ(Post(kOpenRoute, Body("recordings", kRecording)).status, 200);
    EXPECT_EQ(agent.Count(AgentOp::OpenExternal), 1u);
    EXPECT_EQ(agent.Count(AgentOp::Reveal), 0u);
    EXPECT_EQ(Post(kRevealRoute, Body("recordings", kRecording)).status, 200);
    EXPECT_EQ(agent.Count(AgentOp::Reveal), 1u);
    EXPECT_EQ(agent.Count(AgentOp::OpenExternal), 1u);
}

TEST_F(LibraryFixture, OpenRefusesItsMethodItsNamesAndAMissingFolderWithoutAsking) {
    // The method: this is a mutation, so a read is refused by the route rather than answered with a listing.
    auto response = Exchange(Request("GET", kOpenRoute));
    EXPECT_EQ(response.status, 405);
    EXPECT_EQ(ErrorCode(response), "method_not_allowed");
    for (const std::string& body : {
             std::string("{\"folder\":\"recordings\"}"),
             Body("recordings", "..\\capture.mp4"),
             Body("recordings", "capture.mp4 "),
             Body("recordings", "capture.exe"),
             Body("videos", kRecording),
             std::string("not json"),
         }) {
        response = Post(kOpenRoute, body);
        EXPECT_EQ(response.status, 400) << body;
        const std::string code = ErrorCode(response);
        EXPECT_TRUE(code == "invalid_name" || code == "invalid_body") << body << " answered " << code;
    }
    // A folder the settings do not name is not joined at all.
    runtime.settings_paths.output_dir.clear();
    response = Post(kOpenRoute, Body("recordings", kRecording));
    EXPECT_EQ(response.status, 503);
    EXPECT_EQ(ErrorCode(response), "library_unavailable");
    EXPECT_EQ(ErrorMessage(response), "Capture Engine does not know where your recordings are.");
    EXPECT_TRUE(agent.requests.empty()) << "a refused request was joined and sent";
}

TEST_F(LibraryFixture, OpensRefusalIsTheAgentsSentenceInItsOwnWords) {
    agent.open_external_status = AgentStatus::Refused;
    auto response = Post(kOpenRoute, Body("recordings", kRecording));
    EXPECT_EQ(response.status, 409);
    EXPECT_EQ(ErrorCode(response), "open_refused");
    // The sentence is the agent's - the shell's own code is in it - and it carries no path.
    EXPECT_EQ(ErrorMessage(response), agent.open_external_sentence);
    EXPECT_TRUE(ErrorMessage(response).find("Videos") == std::string::npos) << "the answer carried a path";
    agent.open_external_status = AgentStatus::NotImplementedInThisBuild;
    EXPECT_EQ(Post(kOpenRoute, Body("recordings", kRecording)).status, 501);
    agent.open_external_status = AgentStatus::Ok;
}

TEST_F(LibraryFixture, AMutationsRefusalIsTheAgentsSentenceAndCarriesNoPath) {
    agent.recycle_status = AgentStatus::Refused;
    auto response = Post(kRecycleRoute, Body("recordings", kRecording));
    EXPECT_EQ(response.status, 409);
    EXPECT_EQ(ErrorCode(response), "recycle_refused");
    EXPECT_EQ(ErrorMessage(response), agent.recycle_sentence);
    EXPECT_TRUE(ErrorMessage(response).find("Videos") == std::string::npos) << "the answer carried a path";

    agent.reveal_status = AgentStatus::NotImplementedInThisBuild;
    EXPECT_EQ(Post(kRevealRoute, Body("recordings", kRecording)).status, 501);

    agent.rename_status = AgentStatus::Internal;
    response = Post(kRenameRoute, Body("recordings", kRecording, "opening.mp4"));
    EXPECT_EQ(response.status, 502);
    EXPECT_EQ(ErrorCode(response), "agent_failed");
}

TEST_F(LibraryFixture, NoFolderOfTheSettingsMeansNothingIsJoined) {
    runtime.settings_paths.screenshot_dir.clear();
    auto response = Post(kRecycleRoute, Body("screenshots", kScreenshot));
    EXPECT_EQ(response.status, 503);
    EXPECT_EQ(ErrorCode(response), "library_unavailable");
    EXPECT_EQ(ErrorMessage(response), "Capture Engine does not know where your screenshots are.");

    runtime.paths_known = false;
    response = Post(kRenameRoute, Body("recordings", kRecording, "a.mp4"));
    EXPECT_EQ(response.status, 503);
    EXPECT_EQ(ErrorCode(response), "library_unavailable");
    EXPECT_TRUE(agent.requests.empty());
}

TEST_F(LibraryFixture, AMutationReplyThisBuildCannotReadIsItsOwnFailure) {
    // A rename whose reply carries no path names nothing a page could show, and a recycle whose field is negative is
    // not a size.
    agent.answer = [](const ce::frontend::agent::AgentFrame& request) {
        ce::frontend::agent::AgentFrame reply;
        reply.request_id = request.request_id;
        reply.op = request.op;
        reply.status = AgentStatus::Ok;
        if (request.op == AgentOp::Recycle)
            reply.fields = {-1};
        return reply;
    };
    EXPECT_EQ(Post(kRenameRoute, Body("recordings", kRecording, "opening.mp4")).status, 502);
    const auto response = Post(kRecycleRoute, Body("recordings", kRecording));
    EXPECT_EQ(response.status, 502);
    EXPECT_EQ(ErrorCode(response), "library_unreadable");
}

// ---- the router and the page ---------------------------------------------------------------------------------

TEST_F(LibraryFixture, TheRouterServesTheLibraryAddresses) {
    ce::frontend::webui::AssetBundle assets;
    std::string error;
    ASSERT_TRUE(assets.Parse(ce::frontend::webui::testing::PackBundleForTest({{"index.html", "<html></html>"}}), error))
        << error;
    ce::frontend::webui::MemoryPreferencesStore preferences;
    ce::frontend::webui::WebUiRouter router(runtime, assets, preferences);
    ce::frontend::webui::RouteContext context;
    context.session_prefix = "/s/abc";
    context.api_version = "2.3";
    context.app_version = "0.1.1";

    // The server strips the per-session prefix before it dispatches (webui_server.cpp), so the router only ever sees
    // the path after it - which is what this row hands over.
    ce::frontend::webui::HttpResponse listing;
    EXPECT_EQ(router.Handle(Request("GET", kListRoute), context, listing),
              ce::frontend::webui::RouteOutcome::Handled);
    EXPECT_EQ(listing.status, 200);
    ce::frontend::webui::HttpResponse unknown;
    EXPECT_EQ(router.Handle(Request("GET", "/api/v1/library/thumbnails"), context, unknown),
              ce::frontend::webui::RouteOutcome::Handled);
    EXPECT_EQ(unknown.status, 404);
    EXPECT_EQ(ErrorCode(unknown), "not_found");
}

TEST_F(LibraryFixture, TheShellLoadsThePageAndThePageSpeaksThisContract) {
    const std::string shell = ReadRepositoryFile("frontend/webui/assets/js/boot.js");
    EXPECT_NE(shell.find("ce.library"), std::string::npos) << "boot.js does not mount the Library page";
    const std::string index = ReadRepositoryFile("frontend/webui/assets/index.html");
    for (const char* asset : {"js/library.js", "js/library_dialog.js", "js/player.js", "styles/library.css"})
        EXPECT_NE(index.find(asset), std::string::npos) << asset << " is not loaded by the shell";
    const std::string page = ReadRepositoryFile("frontend/webui/assets/js/library.js");
    for (const std::string_view path :
         {library_api::kListPath, library_api::kInfoPath, library_api::kImagePath, library_api::kRenamePath,
          library_api::kRecyclePath, library_api::kRevealPath, library_api::kOpenPath}) {
        EXPECT_NE(page.find(path.substr(1)), std::string::npos)
            << "the page does not ask for " << std::string(path.substr(1));
    }
    // The two serve paths the lightbox plays through are the media route's, and the page names them as they are.
    EXPECT_NE(page.find("api/v1/library/media?path="), std::string::npos);
    EXPECT_NE(page.find("api/v1/library/segment?path="), std::string::npos);
}

}  // namespace
