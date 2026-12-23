// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The page's event set over the fake facade (llm-wiki/webui-plan.md 5.6, webui_events.h): the payload of every event,
// the ABI adapter that produces its fields out of a ce_event_t, one frame per occurrence, nothing for an empty queue,
// the settings revision, and a client that stopped reading not stalling the drain. Clock, transport and facade are
// injected; nothing here sleeps and no socket is opened.
#include "frontend/webui/webui_events.h"
#include "frontend/webui/webui_runtime_facade_capi.h"
#include "frontend/webui/webui_server.h"

#include "include/cengine/cengine.h"
#include "tests/webui_fakes.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

using ce::frontend::webui::AssetBundle;
using ce::frontend::webui::DescribeRuntimeEvent;
using ce::frontend::webui::FromRuntimeEvent;
using ce::frontend::webui::MemoryPreferencesStore;
using ce::frontend::webui::RandomBytes;
using ce::frontend::webui::RuntimeEvent;
using ce::frontend::webui::RuntimeEventKind;
using ce::frontend::webui::SseEvent;
using ce::frontend::webui::WebUiServer;
using ce::frontend::webui::WebUiServerConfig;
using ce::frontend::webui::WebUiSocket;
using ce::frontend::webui::testing::FakeRuntime;
using ce::frontend::webui::testing::FakeTransport;
using ce::frontend::webui::testing::PackBundleForTest;

RandomBytes FixedRandom() {
    return [](uint8_t* buffer, size_t length) {
        for (size_t index = 0; index < length; ++index)
            buffer[index] = static_cast<uint8_t>(index * 13 + 1);
        return true;
    };
}

// The event a runtime reports, as the adapter that owns the ABI would translate it (webui_runtime_facade_capi.h).
RuntimeEvent ScreenshotEvent(const std::string& file, bool ok = true, std::string message = {}) {
    RuntimeEvent event;
    event.kind = RuntimeEventKind::Screenshot;
    event.ok = ok;
    event.file = file;
    event.file_count = ok ? 1 : 0;
    event.message = std::move(message);
    return event;
}

// How often `needle` occurs in `text`: the frame counter these tests assert on.
size_t CountOf(const std::string& text, const std::string& needle) {
    if (needle.empty())
        return 0;
    size_t count = 0;
    for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + needle.size()))
        ++count;
    return count;
}

// One server over the fakes, with the handshake the event stream needs.
struct Fixture {
    FakeTransport transport;
    FakeRuntime runtime;
    MemoryPreferencesStore preferences;
    AssetBundle assets;
    std::string errors;
    std::vector<std::string> log;
    std::unique_ptr<WebUiServer> server;
    bool started = false;

    Fixture() {
        std::string error;
        if (!assets.Parse(PackBundleForTest({{"index.html", "<html>shell</html>"}}), error))
            errors = error;
        WebUiServerConfig config;
        config.app_version = "1.2.3";
        server = std::make_unique<WebUiServer>(
            transport, runtime, preferences, assets, FixedRandom(),
            [this](int32_t, const std::string& line) { log.push_back(line); }, config);
        std::string start_error;
        started = server->Start(start_error);
        if (!started)
            errors += start_error;
    }

    std::string prefix() const {
        return "/s/" + server->session_prefix();
    }
    std::string host() const {
        return "127.0.0.1:" + std::to_string(transport.bound_port);
    }

    // The cookie the bootstrap redirect set, for the stream request that follows.
    std::string Cookie(int64_t now_ms) {
        const std::string token = server->IssueBootstrapToken(now_ms);
        const auto socket = transport.Connect();
        transport.Deliver(socket,
                          "GET " + prefix() + "/auth?token=" + token + " HTTP/1.1\r\nHost: " + host() + "\r\n\r\n");
        server->RunOnce(now_ms, 0);
        const std::string response = transport.Output(socket);
        const std::string marker = "Set-Cookie: ce_sid=";
        const size_t begin = response.find(marker);
        if (begin == std::string::npos)
            return {};
        const size_t value_begin = begin + marker.size();
        const size_t end = response.find(';', value_begin);
        return response.substr(value_begin, end == std::string::npos ? end : end - value_begin);
    }

    // An upgraded event stream at `now_ms`: the socket whose output carries its frames.
    WebUiSocket OpenStream(const std::string& cookie, int64_t now_ms) {
        const auto socket = transport.Connect();
        transport.Deliver(socket, "GET " + prefix() + "/events HTTP/1.1\r\nHost: " + host() +
                                      "\r\nCookie: ce_sid=" + cookie + "\r\n\r\n");
        server->RunOnce(now_ms, 0);
        return socket;
    }
};

// ---- the payloads -------------------------------------------------------------------------------------------

TEST(WebUiEvents, ARecordingTransitionCarriesTheStatusDocumentsOwnNames) {
    SseEvent frame;
    RuntimeEvent event;
    event.kind = RuntimeEventKind::RecordingState;
    event.state = "live";
    event.mode = "video";
    event.recording_id = 7;
    ASSERT_TRUE(DescribeRuntimeEvent(event, frame));
    EXPECT_EQ(frame.name, "recording");
    EXPECT_EQ(frame.data,
              "{\"phase\":\"started\",\"state\":\"live\",\"mode\":\"video\",\"recordingId\":7,"
              "\"file\":\"\",\"message\":\"\"}");
    // Idle and stopping are the same end of the recording, and a replay buffer is its own mode.
    event.state = "idle";
    event.mode = "replay_buffer";
    ASSERT_TRUE(DescribeRuntimeEvent(event, frame));
    EXPECT_EQ(frame.data,
              "{\"phase\":\"stopped\",\"state\":\"idle\",\"mode\":\"replay_buffer\",\"recordingId\":7,"
              "\"file\":\"\",\"message\":\"\"}");
}

TEST(WebUiEvents, AFinishedRecordingNamesItsFile) {
    SseEvent frame;
    RuntimeEvent event;
    event.kind = RuntimeEventKind::RecordingFinalized;
    event.recording_id = 12;
    event.file = "recording-01.mp4";
    ASSERT_TRUE(DescribeRuntimeEvent(event, frame));
    EXPECT_EQ(frame.name, "recording");
    EXPECT_EQ(frame.data,
              "{\"phase\":\"finalized\",\"recordingId\":12,\"file\":\"recording-01.mp4\","
              "\"message\":\"\"}");
    // A finalization the runtime reports as failed says why, and the page shows that sentence as an error.
    event.ok = false;
    event.message = "the disk is full";
    ASSERT_TRUE(DescribeRuntimeEvent(event, frame));
    EXPECT_EQ(frame.data,
              "{\"phase\":\"failed\",\"recordingId\":12,\"file\":\"recording-01.mp4\","
              "\"message\":\"the disk is full\"}");
    // A repaired recording is its own phase: the tray words its balloon differently, and so does the page.
    event.kind = RuntimeEventKind::RecordingRecovered;
    event.ok = true;
    event.message.clear();
    ASSERT_TRUE(DescribeRuntimeEvent(event, frame));
    EXPECT_EQ(frame.data,
              "{\"phase\":\"recovered\",\"recordingId\":12,\"file\":\"recording-01.mp4\","
              "\"message\":\"\"}");
    // A repair that itself failed is a failure, not a recovery.
    event.ok = false;
    event.message = "the file is not a recording";
    ASSERT_TRUE(DescribeRuntimeEvent(event, frame));
    EXPECT_EQ(frame.data,
              "{\"phase\":\"failed\",\"recordingId\":12,\"file\":\"recording-01.mp4\","
              "\"message\":\"the file is not a recording\"}");
}

TEST(WebUiEvents, AReplaySaysWhetherItWasSaved) {
    SseEvent frame;
    RuntimeEvent event;
    event.kind = RuntimeEventKind::ReplaySaved;
    event.recording_id = 5;
    event.file = "clip.mp4";
    ASSERT_TRUE(DescribeRuntimeEvent(event, frame));
    EXPECT_EQ(frame.name, "replay");
    EXPECT_EQ(frame.data, "{\"ok\":true,\"recordingId\":5,\"file\":\"clip.mp4\",\"message\":\"\"}");
    // A saved clip may carry a hint (a degraded save says what was lost), which the page keeps visible.
    event.message = "the last second was lost";
    ASSERT_TRUE(DescribeRuntimeEvent(event, frame));
    EXPECT_EQ(frame.data,
              "{\"ok\":true,\"recordingId\":5,\"file\":\"clip.mp4\","
              "\"message\":\"the last second was lost\"}");
    event.ok = false;
    event.file.clear();
    event.recording_id = 0;
    event.message = "the output folder is not writable";
    ASSERT_TRUE(DescribeRuntimeEvent(event, frame));
    EXPECT_EQ(frame.data,
              "{\"ok\":false,\"recordingId\":0,\"file\":\"\","
              "\"message\":\"the output folder is not writable\"}");
}

TEST(WebUiEvents, AScreenshotCountsTheFilesOneCaptureWrote) {
    SseEvent frame;
    RuntimeEvent event;
    event.kind = RuntimeEventKind::Screenshot;
    event.file = "shot-01.png";
    event.file_count = 2;
    ASSERT_TRUE(DescribeRuntimeEvent(event, frame));
    EXPECT_EQ(frame.name, "screenshot");
    EXPECT_EQ(frame.data, "{\"ok\":true,\"file\":\"shot-01.png\",\"count\":2,\"message\":\"\"}");
    event.ok = false;
    event.file.clear();
    event.file_count = 0;
    event.message = "the encoder refused the image";
    ASSERT_TRUE(DescribeRuntimeEvent(event, frame));
    EXPECT_EQ(frame.data, "{\"ok\":false,\"file\":\"\",\"count\":0,\"message\":\"the encoder refused the image\"}");
}

TEST(WebUiEvents, AHotkeyIsTheRuntimeConfigText) {
    SseEvent frame;
    RuntimeEvent event;
    event.kind = RuntimeEventKind::HotkeyCaptured;
    event.combo = "CTRL+SHIFT+F10";
    ASSERT_TRUE(DescribeRuntimeEvent(event, frame));
    EXPECT_EQ(frame.name, "hotkey");
    EXPECT_EQ(frame.data, "{\"combo\":\"CTRL+SHIFT+F10\"}");
    // A canceled or timed-out capture is the empty combo, never a missing member.
    event.combo.clear();
    ASSERT_TRUE(DescribeRuntimeEvent(event, frame));
    EXPECT_EQ(frame.data, "{\"combo\":\"\"}");
}

// A finished command names the request it answers, so a page can wait for the one it started: the settings apply
// answers before the engine thread writes config.ini, and only this frame says whether the write worked.
TEST(WebUiEvents, ACompletedCommandNamesItsRequestAndOutcome) {
    SseEvent frame;
    RuntimeEvent event;
    event.kind = RuntimeEventKind::CommandCompleted;
    event.request = 42;
    event.ok = false;
    event.message = "config.ini could not be written (Windows error 5)";
    ASSERT_TRUE(DescribeRuntimeEvent(event, frame));
    EXPECT_EQ(frame.name, "command");
    EXPECT_EQ(frame.data,
              "{\"request\":42,\"ok\":false,\"canceled\":false,\"message\":\"config.ini could not be written (Windows error 5)\"}");
}

// A message with a quote and a newline goes through the writer's escaping: a payload is one JSON document, and the
// frame stays one data field.
TEST(WebUiEvents, ADiagnosticIsEscaped) {
    SseEvent frame;
    ASSERT_TRUE(DescribeRuntimeEvent(ScreenshotEvent("", false, "a \"quoted\" line\nsecond"), frame));
    EXPECT_EQ(frame.data, "{\"ok\":false,\"file\":\"\",\"count\":0,\"message\":\"a \\\"quoted\\\" line\\nsecond\"}");
    const std::string wire = ce::frontend::webui::SseHub::FormatEvent(frame.name, frame.data);
    EXPECT_EQ(CountOf(wire, "\ndata: "), 1u) << wire;
}

// ---- the ABI adapter ----------------------------------------------------------------------------------------
//
// Every payload row above hands DescribeRuntimeEvent a RuntimeEvent that is already plain data, so it proves the
// describers rather than the translation that produces their fields. These rows run FromRuntimeEvent over a real
// ce_event_t - a plain struct, so no runtime is needed - and assert what it fills: the kind each ABI code becomes, the
// union member the fields are read from, and the leaf name a page is allowed to see.

// A path the runtime reports and the leaf name the page must be told instead: the folder is the user's own business
// (webui_events.h, frontend/app/runtime_notice.cpp words the tray's balloon on the same rule).
constexpr char kOutputPath[] = "C:\\Users\\TestUser\\Videos\\clip.mp4";
constexpr char kOutputLeaf[] = "clip.mp4";

TEST(WebUiEvents, TheAdapterTurnsARecordingStateIntoTheStatusDocumentsOwnNames) {
    ce_event_t raw{};
    raw.type = CE_EVENT_RECORDING_STATE;
    raw.data.recording.recording_id = 9;
    raw.data.recording.state = CE_RECORDING_LIVE;
    raw.data.recording.mode = CE_MODE_REPLAY_BUFFER;
    raw.data.recording.failure = 0;
    raw.message = nullptr;
    RuntimeEvent event;
    ASSERT_TRUE(FromRuntimeEvent(raw, event));
    EXPECT_EQ(event.kind, RuntimeEventKind::RecordingState);
    EXPECT_TRUE(event.ok);
    EXPECT_EQ(event.state, "live");
    EXPECT_EQ(event.mode, "replay_buffer");
    EXPECT_EQ(event.recording_id, 9u);
    EXPECT_TRUE(event.file.empty()) << "a transition carries no file, whatever the last recording wrote";
    EXPECT_TRUE(event.message.empty()) << "a NULL message is nothing to show, not a null";
    // The document the page reads, built from the translated event alone.
    SseEvent frame;
    ASSERT_TRUE(DescribeRuntimeEvent(event, frame));
    EXPECT_EQ(frame.name, "recording");
    EXPECT_EQ(frame.data,
              "{\"phase\":\"started\",\"state\":\"live\",\"mode\":\"replay_buffer\",\"recordingId\":9,"
              "\"file\":\"\",\"message\":\"\"}");
}

TEST(WebUiEvents, TheAdapterReadsTheRecordingIntegrityFailureTheAppLoopAlsoReads) {
    ce_event_t raw{};
    raw.type = CE_EVENT_RECORDING_STATE;
    raw.data.recording.state = CE_RECORDING_STOPPING;
    raw.data.recording.mode = CE_MODE_AUDIO_ONLY;
    raw.data.recording.failure = 7;
    raw.message = "the muxer lost the tail";
    RuntimeEvent event;
    ASSERT_TRUE(FromRuntimeEvent(raw, event));
    EXPECT_FALSE(event.ok) << "the integrity failure the app's own loop reads marks the transition failed";
    EXPECT_EQ(event.state, "stopping");
    EXPECT_EQ(event.mode, "audio");
    EXPECT_EQ(event.message, "the muxer lost the tail");
}

TEST(WebUiEvents, TheAdapterReportsOnlyTheLeafNameOfAnOutputPath) {
    // One ABI path, the three file events that carry it and a screenshot's own member: every one of them reaches the
    // page as the leaf name, which is what webui_events.h promises and what the goldens above cannot show.
    const char* const paths[] = {kOutputPath};
    ce_event_t raw{};
    raw.status = CE_OK;
    raw.data.finalized.recording_id = 12;
    raw.data.finalized.output_path = kOutputPath;
    RuntimeEvent event;
    SseEvent frame;

    raw.type = CE_EVENT_RECORDING_FINALIZED;
    ASSERT_TRUE(FromRuntimeEvent(raw, event));
    EXPECT_EQ(event.kind, RuntimeEventKind::RecordingFinalized);
    EXPECT_TRUE(event.ok);
    EXPECT_EQ(event.recording_id, 12u);
    EXPECT_EQ(event.file, kOutputLeaf) << "a page is told the leaf name, never the folder";
    EXPECT_TRUE(event.message.empty());
    ASSERT_TRUE(DescribeRuntimeEvent(event, frame));
    EXPECT_EQ(frame.name, "recording");
    EXPECT_EQ(frame.data, "{\"phase\":\"finalized\",\"recordingId\":12,\"file\":\"clip.mp4\",\"message\":\"\"}");

    // A recovered recording is its own ABI code over the same union member: same id, same leaf rule.
    raw.type = CE_EVENT_RECORDING_RECOVERED;
    ASSERT_TRUE(FromRuntimeEvent(raw, event));
    EXPECT_EQ(event.kind, RuntimeEventKind::RecordingRecovered);
    EXPECT_TRUE(event.ok);
    EXPECT_EQ(event.recording_id, 12u);
    EXPECT_EQ(event.file, kOutputLeaf);
    ASSERT_TRUE(DescribeRuntimeEvent(event, frame));
    EXPECT_EQ(frame.data, "{\"phase\":\"recovered\",\"recordingId\":12,\"file\":\"clip.mp4\",\"message\":\"\"}");

    // A saved replay clip: the same member again, under the replay event's own name and payload.
    raw.type = CE_EVENT_REPLAY_SAVED;
    ASSERT_TRUE(FromRuntimeEvent(raw, event));
    EXPECT_EQ(event.kind, RuntimeEventKind::ReplaySaved);
    EXPECT_TRUE(event.ok);
    EXPECT_EQ(event.recording_id, 12u);
    EXPECT_EQ(event.file, kOutputLeaf);
    ASSERT_TRUE(DescribeRuntimeEvent(event, frame));
    EXPECT_EQ(frame.name, "replay");
    EXPECT_EQ(frame.data, "{\"ok\":true,\"recordingId\":12,\"file\":\"clip.mp4\",\"message\":\"\"}");

    // A screenshot arrives through its own member: the first path of what one capture wrote, and the count beside it.
    raw.type = CE_EVENT_SCREENSHOT;
    raw.data.screenshot.paths = paths;
    raw.data.screenshot.path_count = 1;
    ASSERT_TRUE(FromRuntimeEvent(raw, event));
    EXPECT_EQ(event.kind, RuntimeEventKind::Screenshot);
    EXPECT_TRUE(event.ok);
    EXPECT_EQ(event.file, kOutputLeaf);
    EXPECT_EQ(event.file_count, 1u);
    ASSERT_TRUE(DescribeRuntimeEvent(event, frame));
    EXPECT_EQ(frame.name, "screenshot");
    EXPECT_EQ(frame.data, "{\"ok\":true,\"file\":\"clip.mp4\",\"count\":1,\"message\":\"\"}");
}

TEST(WebUiEvents, TheAdapterReadsAFailureFromTheEventStatus) {
    // A finalization, a repair and a replay the runtime reported as failed: the status, never the union member, is the
    // outcome, and a failed finalization still names the file it could not finish.
    ce_event_t raw{};
    raw.status = CE_E_INTERNAL;
    raw.data.finalized.recording_id = 12;
    raw.data.finalized.output_path = kOutputPath;
    raw.message = "the disk is full";
    RuntimeEvent event;
    SseEvent frame;

    raw.type = CE_EVENT_RECORDING_FINALIZED;
    ASSERT_TRUE(FromRuntimeEvent(raw, event));
    EXPECT_FALSE(event.ok);
    EXPECT_EQ(event.file, kOutputLeaf);
    EXPECT_EQ(event.message, "the disk is full");
    ASSERT_TRUE(DescribeRuntimeEvent(event, frame));
    EXPECT_EQ(frame.data,
              "{\"phase\":\"failed\",\"recordingId\":12,\"file\":\"clip.mp4\","
              "\"message\":\"the disk is full\"}");

    raw.type = CE_EVENT_RECORDING_RECOVERED;
    ASSERT_TRUE(FromRuntimeEvent(raw, event));
    EXPECT_EQ(event.kind, RuntimeEventKind::RecordingRecovered);
    EXPECT_FALSE(event.ok) << "a repair that itself failed is a failure, not a recovery";
    ASSERT_TRUE(DescribeRuntimeEvent(event, frame));
    EXPECT_EQ(frame.data,
              "{\"phase\":\"failed\",\"recordingId\":12,\"file\":\"clip.mp4\","
              "\"message\":\"the disk is full\"}");

    raw.type = CE_EVENT_REPLAY_SAVED;
    ASSERT_TRUE(FromRuntimeEvent(raw, event));
    EXPECT_EQ(event.kind, RuntimeEventKind::ReplaySaved);
    EXPECT_FALSE(event.ok);
    ASSERT_TRUE(DescribeRuntimeEvent(event, frame));
    EXPECT_EQ(frame.name, "replay");
    EXPECT_EQ(frame.data, "{\"ok\":false,\"recordingId\":12,\"file\":\"clip.mp4\",\"message\":\"the disk is full\"}");
}

TEST(WebUiEvents, TheAdapterNamesNoFileForAScreenshotThatWroteNone) {
    // The runtime reports a failed screenshot with no path at all: the adapter dereferences nothing, and the page shows
    // the diagnostic alone.
    ce_event_t raw{};
    raw.type = CE_EVENT_SCREENSHOT;
    raw.status = CE_E_INTERNAL;
    raw.message = "the encoder refused the image";
    RuntimeEvent event;
    ASSERT_TRUE(FromRuntimeEvent(raw, event));
    EXPECT_EQ(event.kind, RuntimeEventKind::Screenshot);
    EXPECT_FALSE(event.ok);
    EXPECT_TRUE(event.file.empty());
    EXPECT_EQ(event.file_count, 0u);
    EXPECT_EQ(event.message, "the encoder refused the image");
    SseEvent frame;
    ASSERT_TRUE(DescribeRuntimeEvent(event, frame));
    EXPECT_EQ(frame.data, "{\"ok\":false,\"file\":\"\",\"count\":0,\"message\":\"the encoder refused the image\"}");
}

TEST(WebUiEvents, TheAdapterReadsTheCapturedComboFromItsOwnMember) {
    ce_event_t raw{};
    raw.type = CE_EVENT_HOTKEY_CAPTURED;
    raw.data.hotkey_captured.combo = "CTRL+SHIFT+F10";
    RuntimeEvent event;
    ASSERT_TRUE(FromRuntimeEvent(raw, event));
    EXPECT_EQ(event.kind, RuntimeEventKind::HotkeyCaptured);
    EXPECT_EQ(event.combo, "CTRL+SHIFT+F10") << "the runtime's config text, never a browser key name";
    EXPECT_TRUE(event.state.empty());
    EXPECT_TRUE(event.mode.empty());
    EXPECT_EQ(event.file_count, 0u);
    SseEvent frame;
    ASSERT_TRUE(DescribeRuntimeEvent(event, frame));
    EXPECT_EQ(frame.name, "hotkey");
    EXPECT_EQ(frame.data, "{\"combo\":\"CTRL+SHIFT+F10\"}");
    // A canceled or timed-out capture is the empty combo, never a missing member.
    raw.data.hotkey_captured.combo = "";
    ASSERT_TRUE(FromRuntimeEvent(raw, event));
    EXPECT_EQ(event.combo, "");
    ASSERT_TRUE(DescribeRuntimeEvent(event, frame));
    EXPECT_EQ(frame.data, "{\"combo\":\"\"}");
}

// COMMAND_COMPLETED carries its request id in the event header and its outcome in `status`, not in a union member.
TEST(WebUiEvents, TheAdapterReadsACommandsRequestAndStatus) {
    ce_event_t raw{};
    raw.type = CE_EVENT_COMMAND_COMPLETED;
    raw.request = 7;
    raw.status = CE_E_IO;
    raw.message = "config.ini could not be written (Windows error 5)";
    RuntimeEvent event;
    ASSERT_TRUE(FromRuntimeEvent(raw, event));
    EXPECT_EQ(event.kind, RuntimeEventKind::CommandCompleted);
    EXPECT_EQ(event.request, 7u);
    EXPECT_FALSE(event.ok);
    EXPECT_EQ(event.message, "config.ini could not be written (Windows error 5)");
    EXPECT_FALSE(event.canceled);
    raw.status = CE_OK;
    raw.message = nullptr;
    ASSERT_TRUE(FromRuntimeEvent(raw, event));
    EXPECT_TRUE(event.ok);
    EXPECT_EQ(event.message, "");
    // A declined permission window is told apart from a failure.
    raw.status = CE_E_CANCELED;
    ASSERT_TRUE(FromRuntimeEvent(raw, event));
    EXPECT_FALSE(event.ok);
    EXPECT_TRUE(event.canceled);
}

// The false answer of webui_events.h: an event no page acts on is refused and `out` is left as the caller handed it
// over, so the caller publishes nothing at all rather than a placeholder.
TEST(WebUiEvents, TheAdapterRefusesAnEventAPageDoesNotActOn) {
    ce_event_t raw{};
    raw.type = CE_EVENT_RUNTIME_STATE;
    raw.data.runtime.state = CE_RUNTIME_READY;
    RuntimeEvent untouched;
    untouched.kind = RuntimeEventKind::HotkeyCaptured;
    untouched.combo = "left alone";
    EXPECT_FALSE(FromRuntimeEvent(raw, untouched));
    EXPECT_EQ(untouched.kind, RuntimeEventKind::HotkeyCaptured);
    EXPECT_EQ(untouched.combo, "left alone");
}

// ---- the server publishes them ------------------------------------------------------------------------------

// An empty queue publishes nothing at all: not a placeholder frame, and not a `settings` event for the revision the
// session started at.
TEST(WebUiEvents, AnEmptyQueuePublishesNothing) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    fixture.runtime.status.settings_revision = 4;
    const std::string cookie = fixture.Cookie(0);
    ASSERT_FALSE(cookie.empty());
    const WebUiSocket socket = fixture.OpenStream(cookie, 1000);
    fixture.server->RunOnce(1250, 0);
    fixture.server->RunOnce(1500, 0);
    const std::string output = fixture.transport.Output(socket);
    for (const char* name : {"recording", "replay", "screenshot", "hotkey", "settings"}) {
        EXPECT_EQ(CountOf(output, std::string("event: ") + name + "\n"), 0u) << name << ": " << output;
    }
    EXPECT_TRUE(fixture.runtime.runtime_events.empty());
}

// One occurrence, one frame: every kind the loop hands over reaches the page exactly once with the document
// webui_events.h documents, the queue is empty afterwards, and a second tick with nothing new publishes nothing.
TEST(WebUiEvents, EachQueuedEventIsPublishedOnce) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    const std::string cookie = fixture.Cookie(0);
    ASSERT_FALSE(cookie.empty());
    const WebUiSocket socket = fixture.OpenStream(cookie, 1000);
    RuntimeEvent recording;
    recording.kind = RuntimeEventKind::RecordingState;
    recording.state = "live";
    recording.mode = "video";
    recording.recording_id = 7;
    RuntimeEvent finalized;
    finalized.kind = RuntimeEventKind::RecordingFinalized;
    finalized.recording_id = 7;
    finalized.file = "recording-01.mp4";
    RuntimeEvent replay;
    replay.kind = RuntimeEventKind::ReplaySaved;
    replay.file = "clip.mp4";
    RuntimeEvent hotkey;
    hotkey.kind = RuntimeEventKind::HotkeyCaptured;
    hotkey.combo = "CTRL+F10";
    fixture.runtime.runtime_events = {recording, finalized, replay, ScreenshotEvent("shot-01.png"), hotkey};
    fixture.server->RunOnce(1100, 0);
    const std::string output = fixture.transport.Output(socket);
    EXPECT_EQ(CountOf(output, "event: recording\n"), 2u) << output;
    EXPECT_EQ(CountOf(output, "event: replay\n"), 1u) << output;
    EXPECT_EQ(CountOf(output, "event: screenshot\n"), 1u) << output;
    EXPECT_EQ(CountOf(output, "event: hotkey\n"), 1u) << output;
    EXPECT_EQ(CountOf(output,
                      "data: {\"phase\":\"started\",\"state\":\"live\",\"mode\":\"video\",\"recordingId\":7,"
                      "\"file\":\"\",\"message\":\"\"}\n"),
              1u)
        << output;
    EXPECT_EQ(CountOf(output,
                      "data: {\"phase\":\"finalized\",\"recordingId\":7,\"file\":\"recording-01.mp4\","
                      "\"message\":\"\"}\n"),
              1u)
        << output;
    EXPECT_EQ(CountOf(output, "data: {\"ok\":true,\"recordingId\":0,\"file\":\"clip.mp4\",\"message\":\"\"}\n"), 1u)
        << output;
    EXPECT_EQ(CountOf(output, "data: {\"ok\":true,\"file\":\"shot-01.png\",\"count\":1,\"message\":\"\"}\n"), 1u)
        << output;
    EXPECT_EQ(CountOf(output, "data: {\"combo\":\"CTRL+F10\"}\n"), 1u) << output;
    EXPECT_TRUE(fixture.runtime.runtime_events.empty()) << "the drain left events behind";
    fixture.server->RunOnce(1200, 0);
    EXPECT_EQ(fixture.transport.Output(socket), output) << "a second tick published the same events again";
}

// The queue is drained even with no page connected, so a screenshot taken while nothing was open does not arrive at
// the next page minutes later: that page loads the current state anyway.
TEST(WebUiEvents, NoConnectedPageDrainsAndDiscards) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    fixture.runtime.runtime_events.push_back(ScreenshotEvent("shot-01.png"));
    fixture.server->RunOnce(1000, 0);
    EXPECT_TRUE(fixture.runtime.runtime_events.empty());
    // A page that connects afterwards gets the stream and no stale frame.
    const std::string cookie = fixture.Cookie(2000);
    const WebUiSocket socket = fixture.OpenStream(cookie, 2000);
    EXPECT_EQ(CountOf(fixture.transport.Output(socket), "event: screenshot\n"), 0u);
}

// The revision rides the status snapshot the 4 Hz sample reads anyway: a change becomes one `settings` event, and a
// sample that shows the same revision again says nothing.
TEST(WebUiEvents, ASettingsRevisionChangeIsAnnouncedOnce) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    fixture.runtime.status.settings_revision = 5;
    const std::string cookie = fixture.Cookie(0);
    ASSERT_FALSE(cookie.empty());
    const WebUiSocket socket = fixture.OpenStream(cookie, 1000);
    // The first sample only records where the session starts: the page just loaded that snapshot.
    EXPECT_EQ(CountOf(fixture.transport.Output(socket), "event: settings\n"), 0u);
    fixture.runtime.status.settings_revision = 6;
    fixture.server->RunOnce(1250, 0);
    const std::string output = fixture.transport.Output(socket);
    EXPECT_EQ(CountOf(output, "event: settings\ndata: {\"revision\":6}\n\n"), 1u) << output;
    // The change is one log line, so an editor that reloaded itself can be explained from the log.
    bool logged = false;
    for (const std::string& line : fixture.log) {
        if (line.find("[WebUI.SSE] settings revision 5 -> 6 (announced, 1 connected)") != std::string::npos)
            logged = true;
    }
    EXPECT_TRUE(logged) << "no [WebUI.SSE] line named the revision change";
    fixture.server->RunOnce(1500, 0);
    fixture.server->RunOnce(1750, 0);
    EXPECT_EQ(CountOf(fixture.transport.Output(socket), "event: settings\n"), 1u)
        << "an unchanged revision was announced again";
    // A second change is news again.
    fixture.runtime.status.settings_revision = 7;
    fixture.server->RunOnce(2000, 0);
    EXPECT_EQ(CountOf(fixture.transport.Output(socket), "event: settings\ndata: {\"revision\":7}\n\n"), 1u);
}

// A runtime that is gone reports no revision, and the server announces none: a "revision 0" would look like a change
// to every page.
TEST(WebUiEvents, AGoneRuntimeAnnouncesNoRevision) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    fixture.runtime.status.settings_revision = 5;
    const std::string cookie = fixture.Cookie(0);
    ASSERT_FALSE(cookie.empty());
    const WebUiSocket socket = fixture.OpenStream(cookie, 1000);
    fixture.runtime.alive = false;
    fixture.server->RunOnce(1250, 0);
    EXPECT_EQ(CountOf(fixture.transport.Output(socket), "event: settings\n"), 0u);
}

// The page that stopped reading is dropped, the one that reads still gets every frame, and the drain finishes: a dead
// client must not hold the loop on a runtime event.
TEST(WebUiEvents, AClientThatStoppedReadingDoesNotStopTheDrain) {
    Fixture fixture;
    ASSERT_TRUE(fixture.started) << fixture.errors;
    const std::string cookie = fixture.Cookie(0);
    ASSERT_FALSE(cookie.empty());
    const WebUiSocket healthy = fixture.OpenStream(cookie, 1000);
    const WebUiSocket stalled = fixture.OpenStream(cookie, 1000);
    fixture.transport.blocked_sockets.insert(stalled);
    ASSERT_EQ(fixture.server->sse_statistics().clients_dropped, 0u);
    // Enough frames to pass the hub's 256 KiB pending-output bound for the page that reads nothing: it loses its slot
    // while the drain runs, and the page that reads keeps receiving the frames that follow.
    const std::string padding(16 * 1024, 'x');
    for (int index = 0; index < 20; ++index)
        fixture.runtime.runtime_events.push_back(ScreenshotEvent("shot.png", true, padding));
    fixture.server->RunOnce(1100, 0);
    EXPECT_TRUE(fixture.runtime.runtime_events.empty()) << "the drain did not finish";
    EXPECT_EQ(fixture.server->sse_statistics().clients_dropped, 1u);
    EXPECT_FALSE(fixture.transport.IsOpen(stalled));
    EXPECT_EQ(CountOf(fixture.transport.Output(healthy), "event: screenshot\n"), 20u);
    // The stream that is still read keeps receiving, so the drain did not stall on the client it dropped.
    fixture.runtime.runtime_events.push_back(ScreenshotEvent("shot-02.png"));
    fixture.server->RunOnce(1200, 0);
    const std::string output = fixture.transport.Output(healthy);
    EXPECT_EQ(CountOf(output, "event: screenshot\n"), 21u) << output;
    EXPECT_EQ(CountOf(output, "data: {\"ok\":true,\"file\":\"shot-02.png\",\"count\":1,\"message\":\"\"}\n"), 1u);
}

}  // namespace
