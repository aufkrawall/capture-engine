// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The two addresses behind the Audio page's list of connected devices, and the meter that reads the real ones.

#include "frontend/webui/webui_audio_routes.h"

#include "frontend/webui/webui_json.h"
#include "tests/webui_fakes.h"

#include <gtest/gtest.h>

#include <map>
#include <set>
#include <string>

namespace {

using ce::frontend::webui::AudioLevelEntry;
using ce::frontend::webui::AudioLevelMeter;
using ce::frontend::webui::AudioLevels;
using ce::frontend::webui::HttpRequest;
using ce::frontend::webui::HttpResponse;
using ce::frontend::webui::JsonKind;
using ce::frontend::webui::JsonLimits;
using ce::frontend::webui::JsonValue;
using ce::frontend::webui::LevelOfPeak;
using ce::frontend::webui::ListenOutcome;
using ce::frontend::webui::WebUiAudioRoutes;

class AudioRoutesTest : public ::testing::Test {
protected:
    HttpResponse Ask(const char* method, const char* path, std::string body = {}) {
        HttpRequest request;
        request.method = method;
        request.path = path;
        request.body = std::move(body);
        HttpResponse response;
        EXPECT_TRUE(routes.Handle(request, request.path, response)) << path;
        return response;
    }
    static std::string ErrorOf(const HttpResponse& response) {
        JsonValue document;
        std::string code;
        if (ParseJson(response.body, document, JsonLimits{}).ok())
            document.GetString("error", code);
        return code;
    }

    ce::frontend::webui::testing::FakeRuntime machine;
    WebUiAudioRoutes routes{machine};
};

TEST_F(AudioRoutesTest, TheLevelsSayWhatIsConnectedAndHowLoudItIs) {
    machine.audio_levels.available = true;
    machine.audio_levels.endpoints = {{"out", false, true, false, 62u}, {"mic", true, false, true, std::nullopt}};
    const HttpResponse response = Ask("GET", "/api/v1/audio/levels");
    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(response.body,
              R"({"endpoints":[{"id":"out","kind":"render","default":true,"communications":false,"level":62},)"
              R"({"id":"mic","kind":"capture","default":false,"communications":true,"level":null}]})");
    machine.audio_levels.available = false;
    EXPECT_EQ(Ask("GET", "api/v1/audio/levels").status, 503) << "an answer that failed is not a machine without devices";
    EXPECT_EQ(Ask("POST", "/api/v1/audio/levels").status, 405);
}

TEST_F(AudioRoutesTest, OnlyARequestThatNamesAMicrophoneOpensOne) {
    EXPECT_EQ(Ask("POST", "/api/v1/audio/listen", R"({"device":"mic"})").body, R"({"listening":true,"seconds":15})");
    machine.listen_outcome = ListenOutcome::Stopped;
    EXPECT_EQ(Ask("POST", "/api/v1/audio/listen", R"({"device":""})").body, R"({"listening":false,"seconds":0})");
    EXPECT_EQ(machine.listened_to, (std::vector<std::string>{"mic", ""}));
    for (const std::string& body : {std::string(), std::string("{}"), std::string(R"({"device":7})"), std::string("mic"),
                                    R"({"device":")" + std::string(2000, 'x') + "\"}"}) {
        EXPECT_EQ(ErrorOf(Ask("POST", "/api/v1/audio/listen", body)), "invalid_body") << body.substr(0, 40);
    }
    EXPECT_EQ(Ask("GET", "/api/v1/audio/listen", R"({"device":"mic"})").status, 405) << "a link must not open one";
    EXPECT_EQ(machine.listened_to.size(), 2u) << "nothing was opened for any of those";
}

TEST_F(AudioRoutesTest, ARefusalSaysWhatToDo) {
    const std::map<ListenOutcome, std::pair<int, std::string>> refusals = {
        {ListenOutcome::UnknownDevice, {404, "unknown_microphone"}},
        {ListenOutcome::Denied, {403, "microphone_denied"}},
        {ListenOutcome::Failed, {503, "microphone_failed"}}};
    for (const auto& [outcome, expected] : refusals) {
        machine.listen_outcome = outcome;
        const HttpResponse response = Ask("POST", "/api/v1/audio/listen", R"({"device":"mic"})");
        EXPECT_EQ(response.status, expected.first);
        EXPECT_EQ(ErrorOf(response), expected.second);
    }
    HttpRequest other;
    other.method = "GET";
    HttpResponse untouched;
    EXPECT_FALSE(routes.Handle(other, "api/v1/audio", untouched)) << "a neighbour stays the router's 404";
}

TEST(AudioLevelTest, TheBarIsReadInDecibels) {
    EXPECT_EQ(LevelOfPeak(0.0f), 0u);
    EXPECT_EQ(LevelOfPeak(-1.0f), 0u);
    EXPECT_EQ(LevelOfPeak(0.0001f), 0u) << "-80 dB is off the bar";
    EXPECT_EQ(LevelOfPeak(0.001f), 0u);
    EXPECT_EQ(LevelOfPeak(0.0316228f), 50u) << "-30 dB";
    EXPECT_EQ(LevelOfPeak(1.0f), 100u);
    EXPECT_EQ(LevelOfPeak(4.0f), 100u);
}

// The real devices of the machine the test runs on, whatever they are: read twice, with no stream opened for it.
TEST(AudioLevelTest, TheMachinesDevicesAreReadWithoutOpeningThem) {
    AudioLevelMeter meter;
    const AudioLevels first = meter.Read();
    if (!first.available)
        GTEST_SKIP() << "this session has no Windows audio service";
    std::set<std::string> ids;
    std::map<bool, int> defaults;
    for (const AudioLevelEntry& entry : first.endpoints) {
        EXPECT_TRUE(ids.insert(entry.id).second) << "listed twice";
        defaults[entry.capture] += entry.is_default ? 1 : 0;
        EXPECT_TRUE(entry.capture || entry.level.has_value()) << "every output has a level";
        if (entry.level) {
            EXPECT_LE(*entry.level, 100u);
        }
    }
    EXPECT_LE(defaults[false], 1);
    EXPECT_LE(defaults[true], 1);
    EXPECT_EQ(meter.Listen("no such device"), ListenOutcome::UnknownDevice);
    EXPECT_EQ(meter.Listen(""), ListenOutcome::Stopped);
    for (const AudioLevelEntry& entry : first.endpoints) {
        if (!entry.capture)
            EXPECT_EQ(meter.Listen(entry.id), ListenOutcome::UnknownDevice) << "an output is no microphone";
    }
    EXPECT_TRUE(meter.Read().available);
}

}  // namespace
