// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// A recording the runtime is still writing, as the web UI's reads treat it (webui_library_internal.h
// IsCaptureBeingWritten): the listing marks it `inProgress`, and the probe, the thumbnail and the two media routes
// refuse it with 409 in_progress without asking the agent to open it.
//
// The 2026-12-12 session: Home's recent captures re-listed on the stop event, asked for a thumbnail of the
// capture_stage_ file while it was being finalized, and the agent's open of it made the final rename fail - the
// recording kept its staging name. A staging file found while nothing is being written is one a failed publication
// left behind: complete, and listed and opened like any other.
#include "tests/webui_library_fixture.h"

#include <gtest/gtest.h>

#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include "common/capture/reserved_capture_output.h"
#include "frontend/webui/webui_library_internal.h"
#include "frontend/webui/webui_media_routes.h"
#include "frontend/webui/webui_thumbnail_routes.h"

namespace {

using ce::frontend::agent::AgentOp;
using ce::frontend::webui::JsonValue;
using ce::frontend::webui::RecordingState;
using ce::test_webui_library::ErrorCode;
using ce::test_webui_library::kRecording;
using ce::test_webui_library::LibraryFixture;
using ce::test_webui_library::ParseBody;
using ce::test_webui_library::Record;
using ce::test_webui_library::Request;
using ce::test_webui_library::TextOf;
namespace library_api = ce::frontend::webui::library_api;
namespace library_detail = ce::frontend::webui::library_detail;

constexpr const char* kStaging = "capture_stage_20261207T101010125Z_p4242_s1.mkv";
constexpr const char* kReplayStaging = "capture_replay_stage_20261207T101010126Z_p4242_s2.mp4";

std::string Narrow(const wchar_t* wide) {
    std::string text;
    for (const wchar_t* character = wide; *character != L'\0'; ++character)
        text.push_back(static_cast<char>(*character));
    return text;
}

const JsonValue* ItemNamed(const JsonValue& body, std::string_view name) {
    const JsonValue* items = body.Member("items");
    if (items == nullptr)
        return nullptr;
    for (const JsonValue& item : items->items) {
        const JsonValue* member = item.Member("name");
        if (member != nullptr && member->text == name)
            return &item;
    }
    return nullptr;
}

bool InProgress(const JsonValue& item) {
    const JsonValue* member = item.Member("inProgress");
    return member != nullptr && member->boolean;
}

TEST(LibraryStagingNames, ThePageKnowsTheRuntimesStagingPrefixes) {
    // The producers' prefixes and the listing's list are one contract written in two modules that cannot include each
    // other; this row is what keeps them equal.
    ASSERT_EQ(std::size(library_api::kStagingPrefixes), 2u);
    EXPECT_EQ(library_api::kStagingPrefixes[0], Narrow(ce::capture_output::kRecordingStagingPrefix));
    EXPECT_EQ(library_api::kStagingPrefixes[1], Narrow(ce::capture_output::kReplayStagingPrefix));
}

TEST(LibraryStagingNames, OnlyTheWholePrefixInFrontOfTheSeedMakesAStagingName) {
    EXPECT_TRUE(library_detail::IsStagingName(kStaging));
    EXPECT_TRUE(library_detail::IsStagingName(kReplayStaging));
    EXPECT_TRUE(library_detail::IsStagingName("capture_stage_20261207T101010125Z_p4242_s1_c3.mkv"));
    EXPECT_FALSE(library_detail::IsStagingName(kRecording));
    // A profile whose own name ends the same way publishes final files under it.
    EXPECT_FALSE(library_detail::IsStagingName("Speedrun_stage_20261207T101010125Z_p4242_s1.mkv"));
    EXPECT_FALSE(library_detail::IsStagingName("my capture_stage_20261207T101010125Z_p4242_s1.mkv"));
    // No seed, no staging name: a file renamed by hand.
    EXPECT_FALSE(library_detail::IsStagingName("capture_stage_copy.mkv"));
}

TEST_F(LibraryFixture, AStagingFileIsMarkedInProgressWhileARecordingRuns) {
    runtime.status.recording.state = RecordingState::Live;
    Script("Videos", {{Record(kRecording, 10), Record(kStaging, 20)}});
    const JsonValue body = ParseBody(Get("api/v1/library"));
    const JsonValue* staging = ItemNamed(body, kStaging);
    const JsonValue* finished = ItemNamed(body, kRecording);
    ASSERT_NE(staging, nullptr);
    ASSERT_NE(finished, nullptr);
    EXPECT_TRUE(InProgress(*staging));
    EXPECT_EQ(finished->Member("inProgress"), nullptr) << "a published recording was marked as being written";
}

TEST_F(LibraryFixture, FinalizationAndAReplaySaveCountAsWriting) {
    runtime.status.recording.state = RecordingState::Idle;
    runtime.status.finalizing_count = 1;
    runtime.settings_paths.replay_dir = runtime.settings_paths.output_dir;
    Script("Videos", {{Record(kStaging, 20), Record(kReplayStaging, 30)}});
    const JsonValue body = ParseBody(Get("api/v1/library"));
    ASSERT_NE(ItemNamed(body, kStaging), nullptr);
    ASSERT_NE(ItemNamed(body, kReplayStaging), nullptr);
    EXPECT_TRUE(InProgress(*ItemNamed(body, kStaging)));
    EXPECT_TRUE(InProgress(*ItemNamed(body, kReplayStaging)));
}

TEST_F(LibraryFixture, AStagingFileLeftBehindIsListedAndProbedLikeAnyOther) {
    // Nothing records and nothing is finalized: the file is a failed publication's, complete and playable.
    Script("Videos", {{Record(kStaging, 20)}});
    const JsonValue body = ParseBody(Get("api/v1/library"));
    const JsonValue* staging = ItemNamed(body, kStaging);
    ASSERT_NE(staging, nullptr);
    EXPECT_EQ(staging->Member("inProgress"), nullptr);
    EXPECT_EQ(TextOf(*staging, "kind"), "recordings");

    EXPECT_EQ(Get("api/v1/library/info", std::string("path=") + kStaging).status, 200);
    EXPECT_EQ(agent.Count(AgentOp::ProbeMedia), 1u);
}

TEST_F(LibraryFixture, ARuntimeThatAnswersNoStatusCountsAsWriting) {
    runtime.alive = false;
    Script("Videos", {{Record(kStaging, 20)}});
    const JsonValue body = ParseBody(Get("api/v1/library"));
    ASSERT_NE(ItemNamed(body, kStaging), nullptr);
    EXPECT_TRUE(InProgress(*ItemNamed(body, kStaging)));
}

TEST_F(LibraryFixture, TheProbeRefusesAFileStillBeingWrittenWithoutAskingTheAgent) {
    runtime.status.recording.state = RecordingState::Stopping;
    const auto response = Get("api/v1/library/info", std::string("path=") + Folder("Videos") + "\\" + kStaging);
    EXPECT_EQ(response.status, 409);
    EXPECT_EQ(ErrorCode(response), "in_progress");
    EXPECT_EQ(agent.Count(AgentOp::ProbeMedia), 0u);
    // A published recording is probed as before while the next one runs.
    EXPECT_EQ(Get("api/v1/library/info", std::string("path=") + kRecording).status, 200);
}

TEST_F(LibraryFixture, TheThumbnailAndMediaRoutesRefuseAFileStillBeingWritten) {
    runtime.status.recording.state = RecordingState::Live;
    std::vector<std::string> lines;
    const auto log = [&lines](int32_t, const std::string& line) { lines.push_back(line); };
    ce::frontend::webui::WebUiThumbnailRoutes thumbnails(runtime, base_.wstring(), log);
    ce::frontend::webui::WebUiMediaRoutes media(runtime, base_.wstring(), log);
    const std::string path = Folder("Videos") + "\\" + kStaging;

    struct Case {
        const char* route;
        std::string query;
    };
    const Case cases[] = {
        {"api/v1/library/thumbnail", "path=" + path + "&width=320&height=180"},
        {"api/v1/library/media", "path=" + path},
        {"api/v1/library/segment", "path=" + path + "&start=0&end=2000&index=0&count=1"},
    };
    for (const Case& one : cases) {
        ce::frontend::webui::HttpResponse response;
        const auto request = Request("GET", one.route, one.query);
        const bool handled = std::string_view(one.route) == "api/v1/library/thumbnail"
                                 ? thumbnails.Handle(request, request.path, response)
                                 : media.Handle(request, request.path, response);
        ASSERT_TRUE(handled) << one.route;
        EXPECT_EQ(response.status, 409) << one.route;
        EXPECT_EQ(ErrorCode(response), "in_progress") << one.route;
    }
    EXPECT_TRUE(agent.requests.empty()) << "a route asked the agent to open a file still being written";
    ASSERT_EQ(lines.size(), 3u);
    EXPECT_NE(lines[0].find("[WebUI.Library] in_progress refused route=thumbnail name=" + std::string(kStaging)),
              std::string::npos)
        << lines[0];
}

}  // namespace
