// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The Library page's reading half (frontend/webui/webui_library_routes.cpp): the listing of the three settings folders,
// one file's probed facts and one picture's bytes. The three mutations are tests/test_webui_library_actions.cpp's.
#include "tests/webui_library_fixture.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

namespace {

using ce::frontend::agent::AgentOp;
using ce::frontend::agent::AgentStatus;
using ce::frontend::webui::JsonValue;
using ce::test_webui_library::ErrorCode;
using ce::test_webui_library::ErrorMessage;
using ce::test_webui_library::IntOf;
using ce::test_webui_library::kRecording;
using ce::test_webui_library::kRecordingMs;
using ce::test_webui_library::kReplay;
using ce::test_webui_library::kScreenshot;
using ce::test_webui_library::kScreenshotHdr;
using ce::test_webui_library::kScreenshotMs;
using ce::test_webui_library::LibraryFixture;
using ce::test_webui_library::ParseBody;
using ce::test_webui_library::Record;
using ce::test_webui_library::TextOf;
namespace library_api = ce::frontend::webui::library_api;

constexpr const char* kListRoute = "api/v1/library";
constexpr const char* kInfoRoute = "api/v1/library/info";
constexpr const char* kImageRoute = "api/v1/library/image";
constexpr const char* kRenameRoute = "api/v1/library/rename";
constexpr const char* kRecycleRoute = "api/v1/library/recycle";
constexpr const char* kRevealRoute = "api/v1/library/reveal";

// ---- the envelope --------------------------------------------------------------------------------------------

TEST_F(LibraryFixture, EachAddressAnswersOnlyItsOwnMethod) {
    Script("Videos", {{Record(kRecording, 100)}});
    EXPECT_EQ(Get(kListRoute).status, 200);
    // The listing asked the agent for its folders; what this row is about is that no refused method adds to that.
    const size_t listing_calls = agent.Count(AgentOp::ListFolder);
    for (const char* path : {kInfoRoute, kImageRoute}) {
        const auto response = Post(path, "{}");
        EXPECT_EQ(response.status, 405) << path;
        EXPECT_EQ(ErrorCode(response), "method_not_allowed");
    }
    for (const char* path : {kRenameRoute, kRecycleRoute, kRevealRoute}) {
        const auto response = Get(path);
        EXPECT_EQ(response.status, 405) << path;
        EXPECT_EQ(ErrorCode(response), "method_not_allowed");
    }
    EXPECT_EQ(agent.Count(AgentOp::ListFolder), listing_calls) << "a refused method reached the agent";
}

TEST_F(LibraryFixture, AnAddressBesideThePageIsNotOurs) {
    ce::frontend::webui::HttpResponse response;
    EXPECT_FALSE(routes->Handle(ce::test_webui_library::Request("GET", "api/v1/library/thumbnails"),
                                "api/v1/library/thumbnails", response));
    EXPECT_FALSE(
        routes->Handle(ce::test_webui_library::Request("GET", "api/v1/libraries"), "api/v1/libraries", response));
}

// ---- the listing --------------------------------------------------------------------------------------------

TEST_F(LibraryFixture, TheListingCarriesEachFoldersItemsAndTheirOwnFacts) {
    Script("Videos", {{Record(kRecording, 734003200), Record("notes.txt", 12), Record("subfolder", 0, false)}});
    Script("Replays", {{Record(kReplay, 1024)}});
    Script("Pictures", {{Record(kScreenshot, 812345), Record(kScreenshotHdr, 191234)}});
    const auto response = Get(kListRoute);
    ASSERT_EQ(response.status, 200);
    const JsonValue body = ParseBody(response);
    ASSERT_NE(body.Member("available"), nullptr);
    EXPECT_TRUE(body.Member("available")->boolean);
    ASSERT_NE(body.Member("truncated"), nullptr);
    EXPECT_FALSE(body.Member("truncated")->boolean);
    const JsonValue* items = body.Member("items");
    ASSERT_NE(items, nullptr);
    ASSERT_EQ(items->items.size(), 3u) << "a note, a folder and the HDR variant of a pair are not items of their own";
    // Newest first: the screenshot, then the replay taken a millisecond after the recording.
    const JsonValue& recording = items->items[2];
    EXPECT_EQ(TextOf(recording, "kind"), "recordings");
    EXPECT_EQ(TextOf(recording, "folder"), "Videos");
    EXPECT_EQ(TextOf(recording, "name"), kRecording);
    EXPECT_EQ(TextOf(recording, "path"), Folder("Videos") + "\\" + kRecording);
    EXPECT_EQ(IntOf(recording, "size"), 734003200);
    EXPECT_EQ(IntOf(recording, "capturedMs"), kRecordingMs);
    EXPECT_EQ(TextOf(items->items[1], "kind"), "replays");
    EXPECT_EQ(IntOf(items->items[1], "capturedMs"), kRecordingMs + 1);
    // The pair: the SDR PNG is the item, because it is the one every machine can picture, and the AVIF rides along.
    const JsonValue& picture = items->items[0];
    EXPECT_EQ(TextOf(picture, "kind"), "screenshots");
    EXPECT_EQ(TextOf(picture, "folder"), "Pictures");
    EXPECT_EQ(TextOf(picture, "name"), kScreenshot);
    EXPECT_EQ(IntOf(picture, "capturedMs"), kScreenshotMs);
    const JsonValue* pair = picture.Member("pair");
    ASSERT_NE(pair, nullptr) << "the HDR variant of the same capture is not carried";
    EXPECT_EQ(TextOf(*pair, "name"), kScreenshotHdr);
    EXPECT_EQ(TextOf(*pair, "path"), Folder("Pictures") + "\\" + kScreenshotHdr);
    EXPECT_EQ(IntOf(*pair, "size"), 191234);
}

TEST_F(LibraryFixture, AHdrOnlyCaptureIsItsOwnRecordAndTheLastFolderMayHoldOnlyPictures) {
    // The "preserve source" policy publishes the AVIF alone, so it is the item; a picture in the videos folder is not a
    // recording and a video in the pictures folder is not a screenshot.
    Script("Pictures", {{Record(kScreenshotHdr, 191234)}});
    Script("Videos", {{Record(kScreenshot, 10), Record(kRecording, 10)}});
    const JsonValue body = ParseBody(Get(kListRoute));
    const JsonValue* items = body.Member("items");
    ASSERT_NE(items, nullptr);
    ASSERT_EQ(items->items.size(), 2u);
    EXPECT_EQ(TextOf(items->items[0], "name"), kScreenshotHdr);
    EXPECT_EQ(TextOf(items->items[1], "name"), kRecording);
    EXPECT_EQ(items->items[0].Member("pair"), nullptr) << "a pair was promised where no second variant exists";
}

TEST_F(LibraryFixture, OneFolderServesBothVideoKindsAndTheNameDecides) {
    // The replay folder is the output folder by default, so the runtime's own name is what tells the two apart.
    runtime.settings_paths.replay_dir = runtime.settings_paths.output_dir;
    Script("Videos", {{Record(kRecording, 10), Record(kReplay, 20)}});
    const JsonValue body = ParseBody(Get(kListRoute));
    const JsonValue* items = body.Member("items");
    ASSERT_NE(items, nullptr);
    ASSERT_EQ(items->items.size(), 2u);
    EXPECT_EQ(TextOf(items->items[0], "kind"), "replays");
    EXPECT_EQ(TextOf(items->items[1], "kind"), "recordings");
    // The settings name the output folder twice (the replay folder is it) and the pictures folder once, so the agent is
    // asked for two folders - and the one named twice only once.
    size_t videos_asked = 0;
    for (const auto& request : agent.requests) {
        if (request.op == AgentOp::ListFolder && !request.strings.empty() && request.strings.front() == Folder("Videos"))
            ++videos_asked;
    }
    EXPECT_EQ(videos_asked, 1u) << "one folder was listed twice";
}

TEST_F(LibraryFixture, TheListingCarriesTheWriteTimeTheAgentListed) {
    // The page dates a name without a capture time by when the file was last written, so a renamed clip still lands
    // under its day; a record without a write time sends nothing rather than a 1970 the page would group by.
    constexpr int64_t kWrittenMs = 1765100000000;
    Script("Videos", {{Record("opening.mp4", 10, true, kWrittenMs), Record(kRecording, 10)}});
    const JsonValue body = ParseBody(Get(kListRoute));
    const JsonValue* items = body.Member("items");
    ASSERT_NE(items, nullptr);
    ASSERT_EQ(items->items.size(), 2u);
    EXPECT_EQ(TextOf(items->items[1], "name"), "opening.mp4");
    EXPECT_EQ(IntOf(items->items[1], "modifiedMs"), kWrittenMs);
    EXPECT_EQ(items->items[1].Member("capturedMs"), nullptr);
    EXPECT_EQ(items->items[0].Member("modifiedMs"), nullptr) << "a record without a write time was given one";
    EXPECT_EQ(IntOf(items->items[0], "capturedMs"), kRecordingMs);
}

TEST_F(LibraryFixture, TheListingMarksTheFilesOnANetworkDrive) {
    // The settings name a drive letter; the agent's canonical answer is the share behind it. The path stays the
    // settings' own spelling, which is what the other routes admit.
    Script("Videos", {{Record(kRecording, 10)}});
    Script("Pictures", {{Record(kScreenshot, 10)}});
    agent.canonical_folders[Folder("Videos")] = "\\\\nas\\media\\Videos";
    const JsonValue body = ParseBody(Get(kListRoute));
    const JsonValue* items = body.Member("items");
    ASSERT_NE(items, nullptr);
    ASSERT_EQ(items->items.size(), 2u);
    ASSERT_NE(items->items[1].Member("network"), nullptr);
    EXPECT_TRUE(items->items[1].Member("network")->boolean);
    EXPECT_EQ(TextOf(items->items[1], "path").rfind(Folder("Videos"), 0), 0u);
    EXPECT_EQ(items->items[0].Member("network"), nullptr) << "a local file says nothing about the network";
}

TEST_F(LibraryFixture, TheListingIsNewestFirstAcrossItsFolders) {
    // Home shows the front of this list. Revert: in folder and name order it showed the six oldest files of a folder
    // whose names start with their date.
    constexpr int64_t kOlder = kRecordingMs - 86400000;
    constexpr int64_t kNewer = kRecordingMs + 86400000;
    Script("Videos", {{Record("2026-11-29 15-51-34.mkv", 10, true, kOlder), Record(kRecording, 10, true, kNewer)}});
    Script("Pictures", {{Record("shot.png", 10, true, kNewer)}});
    const JsonValue body = ParseBody(Get(kListRoute));
    const JsonValue* items = body.Member("items");
    ASSERT_NE(items, nullptr);
    ASSERT_EQ(items->items.size(), 3u);
    EXPECT_EQ(TextOf(items->items[0], "name"), "shot.png");
    EXPECT_EQ(TextOf(items->items[1], "name"), kRecording) << "the name's capture time outranks the write time";
    EXPECT_EQ(TextOf(items->items[2], "name"), "2026-11-29 15-51-34.mkv");
}

TEST_F(LibraryFixture, AFolderThatCannotBeReadLeavesTheOthersOnThePage) {
    // A server that is off must not empty the whole page, and Home's recent captures with it.
    Script("Pictures", {{Record(kScreenshot, 10)}});
    agent.refused_folders.insert(Folder("Videos"));
    const auto response = Get(kListRoute);
    ASSERT_EQ(response.status, 200);
    const JsonValue body = ParseBody(response);
    const JsonValue* items = body.Member("items");
    ASSERT_NE(items, nullptr);
    ASSERT_EQ(items->items.size(), 1u);
    EXPECT_EQ(TextOf(items->items[0], "kind"), "screenshots");
    EXPECT_NE(TextOf(body, "problem").find("Videos"), std::string::npos);
}

TEST_F(LibraryFixture, TheListingSendsATimeOnlyWhenTheNameCarriesOne) {
    // A file renamed by hand carries no seed, so the page is told nothing rather than a time derived from an order this
    // listing does not have.
    Script("Videos", {{Record("opening.mp4", 10), Record("capture_20261307T101010123Z_p1_s0.mp4", 10)}});
    const JsonValue body = ParseBody(Get(kListRoute));
    const JsonValue* items = body.Member("items");
    ASSERT_NE(items, nullptr);
    ASSERT_EQ(items->items.size(), 2u);
    EXPECT_EQ(items->items[0].Member("capturedMs"), nullptr) << "a time was invented for a name without a seed";
    EXPECT_EQ(items->items[1].Member("capturedMs"), nullptr) << "a month 13 was read as an instant";
}

TEST_F(LibraryFixture, TheListingPagesWithTheAgentsOwnPageSizeAndStopsAtItsBudget) {
    Script("Videos", {{Record(kRecording, 10)}});
    ASSERT_EQ(Get(kListRoute).status, 200);
    const auto first =
        std::find_if(agent.requests.begin(), agent.requests.end(),
                     [](const auto& request) { return request.op == AgentOp::ListFolder; });
    ASSERT_NE(first, agent.requests.end());
    // Cursor 0, the agent's own page size, and the folder the settings named: nothing of the request is guessed.
    ASSERT_EQ(first->fields.size(), 2u);
    EXPECT_EQ(first->fields[0], 0);
    EXPECT_EQ(first->fields[1], library_api::kFolderPageEntries);
    ASSERT_EQ(first->strings.size(), 1u);
    EXPECT_EQ(first->strings[0], Folder("Videos"));

    // A folder with more pages than the budget: the answer says the list is cut instead of reading for longer.
    std::vector<std::vector<std::string>> pages;
    pages.reserve(static_cast<size_t>(library_api::kMaxFolderPages) + 2);
    for (int page = 0; page < library_api::kMaxFolderPages + 2; ++page)
        pages.push_back({Record(kRecording, 10)});
    Script("Videos", pages);
    const JsonValue body = ParseBody(Get(kListRoute));
    ASSERT_NE(body.Member("truncated"), nullptr);
    EXPECT_TRUE(body.Member("truncated")->boolean);
    // The budget bounds what one folder may cost: the folder with pages to spare costs exactly the budget, and the
    // empty ones beside it cost their own single page each.
    size_t endless_calls = 0;
    for (const auto& request : agent.requests) {
        if (request.op == AgentOp::ListFolder && !request.strings.empty() && request.strings.front() == Folder("Videos"))
            ++endless_calls;
    }
    const size_t videos_before = 1;  // the first Get above listed it once
    EXPECT_EQ(static_cast<int>(endless_calls - videos_before), library_api::kMaxFolderPages);
}

TEST_F(LibraryFixture, EveryFileOfALargeFolderIsListedAndACallerMayAskForTheNewestFew) {
    // Revert: the page ended after the 240 newest files of a folder and 320 in all, and Home read as much for its six.
    std::vector<std::vector<std::string>> pages(3);
    constexpr int64_t kNewest = 1765100000000;
    int64_t written = kNewest;
    for (std::vector<std::string>& page : pages) {
        for (int64_t index = 0; index < library_api::kFolderPageEntries; ++index, --written)
            page.push_back(Record("clip" + std::to_string(written) + ".mp4", 10, true, written));
    }
    Script("Videos", pages);
    JsonValue body;
    ce::frontend::webui::JsonLimits limits;
    limits.max_bytes = 1024 * 1024;
    limits.max_values = 100000;
    ASSERT_TRUE(ce::frontend::webui::ParseJson(Get(kListRoute).body, body, limits).ok());
    ASSERT_NE(body.Member("items"), nullptr);
    EXPECT_EQ(body.Member("items")->items.size(), 3 * static_cast<size_t>(library_api::kFolderPageEntries));
    EXPECT_FALSE(body.Member("truncated")->boolean);
    EXPECT_EQ(agent.Count(AgentOp::ListFolder), 5u) << "three pages and the two empty folders";

    agent.requests.clear();
    body = ParseBody(Get(kListRoute, "limit=6"));
    ASSERT_EQ(body.Member("items")->items.size(), 6u);
    EXPECT_EQ(IntOf(body.Member("items")->items[0], "modifiedMs"), kNewest);
    EXPECT_EQ(IntOf(body.Member("items")->items[5], "modifiedMs"), kNewest - 5);
    EXPECT_TRUE(body.Member("truncated")->boolean);
    EXPECT_EQ(agent.Count(AgentOp::ListFolder), 3u) << "one page of each folder holds the newest six";

    agent.requests.clear();
    for (const char* query : {"limit=0", "limit=", "limit=-1", "limit=six", "limit=10001", "limit=99999999999"}) {
        const auto refused = Get(kListRoute, query);
        EXPECT_EQ(refused.status, 400) << query;
        EXPECT_EQ(ErrorCode(refused), "invalid_request") << query;
    }
    EXPECT_TRUE(agent.requests.empty());
}

TEST_F(LibraryFixture, EveryPictureOfALargeFolderFindsItsOwnHdrVariant) {
    std::vector<std::string> page;
    for (int index = 0; index < 100; ++index) {
        page.push_back(Record("shot" + std::to_string(index) + ".avif", 1, true, 1000 + index));
        page.push_back(Record("shot" + std::to_string(index) + ".png", 1, true, 1000 + index));
    }
    Script("Pictures", {page});
    const JsonValue body = ParseBody(Get(kListRoute));
    ASSERT_EQ(body.Member("items")->items.size(), 100u);
    for (const JsonValue& item : body.Member("items")->items) {
        const JsonValue* pair = item.Member("pair");
        ASSERT_NE(pair, nullptr) << TextOf(item, "name");
        EXPECT_EQ(TextOf(*pair, "name"), TextOf(item, "name").substr(0, TextOf(item, "name").size() - 4) + ".avif");
    }
}

TEST_F(LibraryFixture, ALimitCountsAScreenshotAndItsHdrVariantAsOneItem) {
    // Revert: the pages were counted for one file per item, so a folder of pairs answered half of what was asked for.
    const size_t page_size = static_cast<size_t>(library_api::kFolderPageEntries);
    std::vector<std::vector<std::string>> pages(3);
    for (size_t file = 0; file < 3 * page_size; ++file) {
        const size_t shot = file / 2;
        pages[file / page_size].push_back(Record("shot" + std::to_string(shot) + (file % 2 == 0 ? ".avif" : ".png"), 1,
                                                 true, 1000000 - static_cast<int64_t>(shot)));
    }
    Script("Pictures", pages);
    JsonValue body;
    ce::frontend::webui::JsonLimits limits;
    limits.max_bytes = 1024 * 1024;
    limits.max_values = 100000;
    ASSERT_TRUE(
        ce::frontend::webui::ParseJson(Get(kListRoute, "limit=" + std::to_string(page_size)).body, body, limits).ok());
    ASSERT_NE(body.Member("items"), nullptr);
    EXPECT_EQ(body.Member("items")->items.size(), page_size);
}

TEST_F(LibraryFixture, AFrameTheListingCannotReadIsItsOwnFailure) {
    // Three fields promise three entries and two arrive: a page that promises more records than it carries would make
    // this route read past its own bound.
    agent.pages[Folder("Videos")] = {{Record(kRecording, 10)}};
    agent.answer = [](const ce::frontend::agent::AgentFrame& request) {
        ce::frontend::agent::AgentFrame reply;
        reply.request_id = request.request_id;
        reply.op = request.op;
        reply.status = AgentStatus::Ok;
        reply.fields = {0, 3, 0};
        reply.strings = {"C:\\Videos", Record(kRecording, 10), Record(kReplay, 10)};
        return reply;
    };
    auto response = Get(kListRoute);
    EXPECT_EQ(response.status, 502);
    EXPECT_EQ(ErrorCode(response), "library_unreadable");

    // A record this build cannot parse is the same answer.
    agent.answer = [](const ce::frontend::agent::AgentFrame& request) {
        ce::frontend::agent::AgentFrame reply;
        reply.request_id = request.request_id;
        reply.op = request.op;
        reply.status = AgentStatus::Ok;
        reply.fields = {0, 1, 0};
        reply.strings = {"C:\\Videos", "a|not-a-size|F|0"};
        return reply;
    };
    response = Get(kListRoute);
    EXPECT_EQ(response.status, 502);
    EXPECT_EQ(ErrorCode(response), "library_unreadable");
}

TEST_F(LibraryFixture, EveryAgentAnswerOfTheListingKeepsItsOwnWords) {
    runtime.agent = nullptr;
    auto response = Get(kListRoute);
    EXPECT_EQ(response.status, 503);
    EXPECT_EQ(ErrorCode(response), "no_agent");

    runtime.agent = &agent;
    agent.list_status = AgentStatus::Refused;
    response = Get(kListRoute);
    EXPECT_EQ(response.status, 409);
    EXPECT_EQ(ErrorCode(response), "folder_refused");
    EXPECT_EQ(ErrorMessage(response), agent.list_sentence);

    agent.list_status = AgentStatus::NotImplementedInThisBuild;
    response = Get(kListRoute);
    EXPECT_EQ(response.status, 501);
    EXPECT_EQ(ErrorCode(response), "not_implemented");

    agent.list_status = AgentStatus::Internal;
    response = Get(kListRoute);
    EXPECT_EQ(response.status, 502);
    EXPECT_EQ(ErrorCode(response), "agent_failed");
}

TEST_F(LibraryFixture, NoFolderOfTheSettingsMeansNothingToList) {
    runtime.paths_known = false;
    JsonValue body = ParseBody(Get(kListRoute));
    ASSERT_NE(body.Member("available"), nullptr);
    EXPECT_FALSE(body.Member("available")->boolean);
    EXPECT_EQ(TextOf(body, "message"), "Capture Engine does not know where your media is.");
    EXPECT_EQ(agent.requests.size(), 0u);

    runtime.paths_known = true;
    runtime.settings_paths = ce::frontend::webui::SettingsPaths{};
    body = ParseBody(Get(kListRoute));
    ASSERT_NE(body.Member("available"), nullptr);
    EXPECT_FALSE(body.Member("available")->boolean);
    EXPECT_EQ(TextOf(body, "message"), "The settings name no folder your recordings, replays or screenshots are in.");
}

// ---- one file's facts ---------------------------------------------------------------------------------------

TEST_F(LibraryFixture, TheProbesAnswerBecomesThePagesFacts) {
    const auto response = Get(kInfoRoute, std::string("path=") + kRecording);
    ASSERT_EQ(response.status, 200);
    const JsonValue body = ParseBody(response);
    EXPECT_EQ(TextOf(body, "container"), "mp4");
    EXPECT_EQ(IntOf(body, "durationMs"), 61234);
    EXPECT_EQ(IntOf(body, "width"), 2560);
    EXPECT_EQ(IntOf(body, "height"), 1440);
    ASSERT_NE(body.Member("video"), nullptr);
    EXPECT_TRUE(body.Member("video")->boolean);
    ASSERT_NE(body.Member("audio"), nullptr);
    EXPECT_TRUE(body.Member("audio")->boolean);
    // The tracks the probe reported, in order: the ordinal is the number the segment route's `audio` parameter takes,
    // so the page hands back exactly what it was given.
    const JsonValue* tracks = body.Member("audioTracks");
    ASSERT_NE(tracks, nullptr);
    ASSERT_EQ(tracks->items.size(), 1u);
    EXPECT_EQ(IntOf(tracks->items[0], "index"), 0);
    EXPECT_EQ(TextOf(tracks->items[0], "codec"), "aac");
    EXPECT_EQ(IntOf(tracks->items[0], "channels"), 2);
    EXPECT_EQ(IntOf(tracks->items[0], "sampleRate"), 48000);
    EXPECT_EQ(TextOf(tracks->items[0], "language"), "und");
    // The op takes one string and no field: the path the page named, exactly as it named it (the agent admits it
    // again).
    const auto* probe = agent.LastRequest(AgentOp::ProbeMedia);
    ASSERT_NE(probe, nullptr);
    EXPECT_TRUE(probe->fields.empty());
    ASSERT_EQ(probe->strings.size(), 1u);
    EXPECT_EQ(probe->strings[0], kRecording);
}

TEST_F(LibraryFixture, TheProbeRefusesWhatItCannotRead) {
    auto response = Get(kInfoRoute);
    EXPECT_EQ(response.status, 400);
    EXPECT_EQ(ErrorCode(response), "invalid_request");
    EXPECT_EQ(agent.Count(AgentOp::ProbeMedia), 0u) << "a request without a path reached the agent";

    agent.probe_status = AgentStatus::Refused;
    response = Get(kInfoRoute, std::string("path=") + kRecording);
    EXPECT_EQ(response.status, 404);
    EXPECT_EQ(ErrorCode(response), "media_unavailable");
    EXPECT_EQ(ErrorMessage(response), agent.probe_sentence);

    // A frame with four fields, a negative duration or a container of 33 bytes is two builds disagreeing.
    agent.probe_status = AgentStatus::Ok;
    const auto malformed = [](const ce::frontend::agent::AgentFrame& reply) {
        return [reply](const ce::frontend::agent::AgentFrame& request) {
            ce::frontend::agent::AgentFrame copy = reply;
            copy.request_id = request.request_id;
            copy.op = request.op;
            return copy;
        };
    };
    ce::frontend::agent::AgentFrame four_fields;
    four_fields.status = AgentStatus::Ok;
    four_fields.fields = {1, 2, 3, 0};
    four_fields.strings = {"p", "mp4"};
    agent.answer = malformed(four_fields);
    EXPECT_EQ(ErrorCode(Get(kInfoRoute, std::string("path=") + kRecording)), "library_unreadable");

    ce::frontend::agent::AgentFrame negative;
    negative.status = AgentStatus::Ok;
    negative.fields = {-1, 2, 3, 0, 1, 0};
    negative.strings = {"p", "mp4"};
    agent.answer = malformed(negative);
    EXPECT_EQ(Get(kInfoRoute, std::string("path=") + kRecording).status, 502);

    ce::frontend::agent::AgentFrame long_container;
    long_container.status = AgentStatus::Ok;
    long_container.fields = {1, 2, 3, 1, 1, 0};
    long_container.strings = {"p", std::string(library_api::kMaxContainerBytes + 1, 'm')};
    agent.answer = malformed(long_container);
    EXPECT_EQ(Get(kInfoRoute, std::string("path=") + kRecording).status, 502);

    // An ordinal that skips one, a channel count that is no number, a language with a separator of the record's own in
    // it and a record too short to be one: each is a frame this build cannot read, because the page must never offer a
    // number the op would refuse.
    for (const std::string& record : {"1|aac|2|48000|und|", "0|aac|two|48000|und|", "0|aac|2|48000|e n|g", "0|aac|2|48000|und", "0|aac"}) {
        agent.tracks = {record};
        EXPECT_EQ(Get(kInfoRoute, std::string("path=") + kRecording).status, 502) << record;
    }
    agent.tracks = {"0|aac|2|48000|und|"};

    // A count that promises two records where one arrives is the same disagreement, seen from the other side.
    ce::frontend::agent::AgentFrame wrong_count;
    wrong_count.status = AgentStatus::Ok;
    wrong_count.fields = {1, 2, 3, 1, 1, 2};
    wrong_count.strings = {"p", "mp4", "0|aac|2|48000|und|"};
    agent.answer = malformed(wrong_count);
    EXPECT_EQ(Get(kInfoRoute, std::string("path=") + kRecording).status, 502);
}

// What the probe can write, this route reads: a track whose layout the file never named (zero channels), one whose rate it
// never named, and a language tag with an underscore in it are records the probe really answers - the rule both ends share
// is agent_protocol.h's, and a reader here with bounds of its own answered "unreadable" for a whole recording the
// segmenter could still play. Revert: restoring the route's own copy of the rules (channels from 1, language without '_')
// turns each of these into a 502.
TEST_F(LibraryFixture, TheRecordsTheProbeCanWriteAreTheOnesTheRouteReads) {
    agent.tracks = {"0|aac|0|48000|und|", "1|pcm_s16le|2|0|eng_us|System audio + a|b"};
    const auto response = Get(kInfoRoute, std::string("path=") + kRecording);
    ASSERT_EQ(response.status, 200);
    const JsonValue body = ParseBody(response);
    const JsonValue* tracks = body.Member("audioTracks");
    ASSERT_NE(tracks, nullptr);
    ASSERT_EQ(tracks->items.size(), 2u);
    EXPECT_EQ(IntOf(tracks->items[0], "channels"), 0) << "the file named no layout";
    EXPECT_EQ(IntOf(tracks->items[0], "sampleRate"), 48000);
    EXPECT_EQ(TextOf(tracks->items[0], "language"), "und") << "the file named no language either";
    EXPECT_EQ(TextOf(tracks->items[1], "codec"), "pcm_s16le");
    EXPECT_EQ(IntOf(tracks->items[1], "sampleRate"), 0) << "the file named no rate";
    EXPECT_EQ(TextOf(tracks->items[1], "language"), "eng_us") << "a tag the file really carries";
    EXPECT_EQ(TextOf(tracks->items[0], "title"), "") << "no name of its own";
    EXPECT_EQ(TextOf(tracks->items[1], "title"), "System audio + a|b") << "whatever the file calls it, separators included";
    // The page's switcher offers an ordinal only where one exists, so the same record list still has to be exactly the
    // op's own count: nothing here is filled in to make a record read.
    EXPECT_EQ(IntOf(body, "durationMs"), 61234);
}

// ---- one picture's bytes ------------------------------------------------------------------------------------

TEST_F(LibraryFixture, APictureIsServedByteForByteWithTheTypeItsExtensionNames) {
    const std::string png("\x89PNG\r\n\x1a\n and eight more bytes");
    WriteFileBytes("shot.png", png);
    agent.native_file = (base_ / "Pictures" / "shot.png").wstring();
    auto response = Get(kImageRoute, std::string("path=") + Folder("Pictures") + "\\shot.png");
    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(response.GetHeader("Content-Type"), "image/png");
    EXPECT_EQ(response.body, png);
    EXPECT_EQ(agent.duplicates, 1);

    WriteFileBytes("shot.avif", "avif bytes");
    agent.native_file = (base_ / "Pictures" / "shot.avif").wstring();
    response = Get(kImageRoute, std::string("path=") + Folder("Pictures") + "\\shot.avif");
    EXPECT_EQ(response.GetHeader("Content-Type"), "image/avif");
    EXPECT_EQ(response.body, "avif bytes");

    WriteFileBytes("shot.JPG", "jpeg bytes");
    agent.native_file = (base_ / "Pictures" / "shot.JPG").wstring();
    response = Get(kImageRoute, std::string("path=") + Folder("Pictures") + "\\shot.JPG");
    EXPECT_EQ(response.GetHeader("Content-Type"), "image/jpeg");
    EXPECT_EQ(response.body, "jpeg bytes");
}

TEST_F(LibraryFixture, OnlyAPictureWithAVersionInItsAddressMayBeKeptByTheBrowser) {
    // Revert: every step back and forth in the full-size view read the whole file again.
    WriteFileBytes("shot.png", "png bytes");
    agent.native_file = (base_ / "Pictures" / "shot.png").wstring();
    const std::string path = std::string("path=") + Folder("Pictures") + "\\shot.png";
    EXPECT_EQ(Get(kImageRoute, path).GetHeader("Cache-Control"), "") << "the server's no-store applies";
    EXPECT_EQ(Get(kImageRoute, path + "&v=").GetHeader("Cache-Control"), "");
    const auto kept = Get(kImageRoute, path + "&v=1765100000000-9");
    EXPECT_EQ(kept.status, 200);
    EXPECT_EQ(kept.GetHeader("Cache-Control"), library_api::kVersionedImageCacheControl);
    EXPECT_EQ(kept.GetHeader("X-Content-Type-Options"), "nosniff");
    EXPECT_NE(kept.GetHeader("Content-Security-Policy"), "");
    // A refusal is never kept: the next request may find the file.
    agent.open_status = AgentStatus::Refused;
    EXPECT_EQ(Get(kImageRoute, path + "&v=1765100000000-9").GetHeader("Cache-Control"), "");
}

TEST_F(LibraryFixture, APathThatIsNoPictureIsRefusedBeforeTheAgentIsAsked) {
    for (const char* path : {"C:\\Pictures\\shot.txt", "C:\\Videos\\capture.mp4", "C:\\Pictures\\noextension"}) {
        const auto response = Get(kImageRoute, std::string("path=") + path);
        EXPECT_EQ(response.status, 415) << path;
        EXPECT_EQ(ErrorCode(response), "unsupported_type");
    }
    EXPECT_EQ(agent.duplicates, 0);
    EXPECT_EQ(agent.Count(AgentOp::OpenForRead), 0u);
    EXPECT_EQ(Get(kImageRoute).status, 400);
}

TEST_F(LibraryFixture, APictureOverTheBoundSaysItsSizeAndSendsNoByte) {
    agent.native_file = MakeSparseFile("huge.png", library_api::kMaxImageBytes + 1);
    const auto response = Get(kImageRoute, std::string("path=") + Folder("Pictures") + "\\huge.png");
    EXPECT_EQ(response.status, 413);
    EXPECT_EQ(ErrorCode(response), "image_too_large");
    EXPECT_NE(ErrorMessage(response).find(std::to_string(library_api::kMaxImageBytes)), std::string::npos);
    EXPECT_TRUE(response.body.find("PNG") == std::string::npos);
}

TEST_F(LibraryFixture, ARefusedOpenAndNoAgentKeepTheirOwnAnswers) {
    const std::string path = std::string("path=") + Folder("Pictures") + "\\shot.png";
    agent.open_status = AgentStatus::Refused;
    auto response = Get(kImageRoute, path);
    EXPECT_EQ(response.status, 404);
    EXPECT_EQ(ErrorCode(response), "media_unavailable");
    EXPECT_EQ(ErrorMessage(response), agent.open_sentence);
    EXPECT_TRUE(ErrorMessage(response).find("Pictures") == std::string::npos) << "the sentence carried a path";

    agent.open_status = AgentStatus::Ok;
    runtime.agent = nullptr;
    response = Get(kImageRoute, path);
    EXPECT_EQ(response.status, 503);
    EXPECT_EQ(ErrorCode(response), "no_agent");
}

}  // namespace
