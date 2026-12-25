// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The lifetime of the tray's desktop-user agent (llm-wiki/webui.md, "Lifetime"; plan section 8): the session starts one
// agent when it first needs one, hands the same link to every route, and ends it with the session - including when the
// server ends the session itself. A start that refuses becomes the sentence the routes answer instead of a process.
//
// Every row drives a fake factory, so no test starts a process. What the agent may touch is decided here too: the
// roots filter is ResolveAgentRoots over an injected read of the runtime's folders, so the empty filter, the dedupe and
// the config_path exclusion have rows instead of hiding in webui_controller.cpp's anonymous namespace. The controller
// class itself is not constructed here: its EnsureStarted needs a live runtime handle, the RCDATA bundle of the shipped
// image and a winsock listener, which a unit test has none of. What the controller runs once per session is the unit
// below, so these rows are that contract; the controller's own part is the wiring and the order (server first, then the
// facade, then the agent), and the last two rows pin the server-side hook that lets the idle path reach the same
// teardown.
#include "frontend/webui/webui_agent_session.h"

#include "frontend/agent/agent_link.h"
#include "frontend/webui/webui_launch.h"
#include "frontend/webui/webui_server.h"
#include "tests/webui_fakes.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

using ce::frontend::agent::AgentFrame;
using ce::frontend::agent::AgentLink;
using ce::frontend::agent::AgentOp;
using ce::frontend::agent::AgentStatus;
using ce::frontend::agent::MakeAgentRequest;
using ce::frontend::webui::AgentPathSource;
using ce::frontend::webui::AgentResolvedPaths;
using ce::frontend::webui::AgentSession;
using ce::frontend::webui::AssetBundle;
using ce::frontend::webui::CommandOutcome;
using ce::frontend::webui::CommandResult;
using ce::frontend::webui::LaunchOptions;
using ce::frontend::webui::LaunchTarget;
using ce::frontend::webui::MemoryPreferencesStore;
using ce::frontend::webui::RandomBytes;
using ce::frontend::webui::ResolveAgentRoots;
using ce::frontend::webui::TrayIntegrity;
using ce::frontend::webui::WebUiPhase;
using ce::frontend::webui::WebUiServer;
using ce::frontend::webui::WebUiServerConfig;
using ce::frontend::webui::testing::FakeRuntime;
using ce::frontend::webui::testing::FakeTransport;
using ce::frontend::webui::testing::PackBundleForTest;

const char kRefusal[] =
    "an elevated tray cannot start the desktop-user agent: the desktop shell's user could not be read";

// What a spawn leaves behind for the test to read. The agent is a fake, so "running" and "stopped" are this record
// rather than a handle: `alive` is the process the session believes it has, `destroyed` the one it released.
struct SpawnRecord {
    int spawned = 0;
    int alive = 0;
    int destroyed = 0;
};

// A started agent that answers one launch: enough for a row to see that the link it was handed is the agent's own.
class RecordingAgent final : public AgentLink {
public:
    explicit RecordingAgent(std::shared_ptr<SpawnRecord> record) : record_(std::move(record)) { ++record_->alive; }
    ~RecordingAgent() override {
        --record_->alive;
        ++record_->destroyed;
    }
    AgentFrame Call(const AgentFrame& request) override {
        AgentFrame reply;
        reply.request_id = request.request_id;
        reply.op = request.op;
        reply.status = AgentStatus::Ok;
        reply.fields.push_back(4321);
        reply.strings.emplace_back("C:\\Games\\game.exe");
        return reply;
    }

private:
    std::shared_ptr<SpawnRecord> record_;
};

// The factory a test hands the session: it counts its calls and answers what the row asked for - a fake agent, or a
// refusal with a reason, which is what a refused start answers in the product.
AgentSession::Spawn MakeSpawn(const std::shared_ptr<SpawnRecord>& record, const std::string& refusal = {}) {
    return [record, refusal](std::string& error) -> std::unique_ptr<AgentLink> {
        ++record->spawned;
        if (!refusal.empty()) {
            error = refusal;
            return nullptr;
        }
        return std::make_unique<RecordingAgent>(record);
    };
}

std::string Joined(const std::vector<std::string>& lines) {
    std::string text;
    for (const std::string& line : lines)
        text += line + "\n";
    return text;
}

RandomBytes FixedRandom() {
    return [](uint8_t* buffer, size_t length) {
        for (size_t index = 0; index < length; ++index)
            buffer[index] = static_cast<uint8_t>(index * 7 + 3);
        return true;
    };
}

// A session that raised its first need, plus the log it wrote: the two lines a lifetime row reads are the refused start
// and the stop.
struct SessionFixture {
    std::shared_ptr<SpawnRecord> record = std::make_shared<SpawnRecord>();
    std::vector<std::string> log;
    std::unique_ptr<AgentSession> session;

    explicit SessionFixture(const std::string& refusal = {}) {
        session = std::make_unique<AgentSession>(MakeSpawn(record, refusal),
                                                [this](int32_t, const std::string& line) { log.push_back(line); });
    }
};

// The first need is the session's, not a route's: a tray that starts, or whose icon is clicked at a page that is
// already open, must spawn nothing.
TEST(WebUiAgentSession, NothingIsSpawnedBeforeTheFirstNeed) {
    SessionFixture fixture;
    EXPECT_EQ(fixture.session->spawn_count(), 0);
    EXPECT_EQ(fixture.record->spawned, 0);
    EXPECT_EQ(fixture.record->alive, 0);
    EXPECT_FALSE(fixture.session->running());
    EXPECT_TRUE(fixture.log.empty()) << Joined(fixture.log);
}

// One agent per session, whatever a page asks for and however often: the second caller gets the same link, and the
// factory was asked exactly once. Also the row that a stopped or refused session keeps answering instead of restarting.
TEST(WebUiAgentSession, OneAgentPerSessionHoweverOftenTheSessionAsks) {
    SessionFixture fixture;
    AgentLink& first = fixture.session->EnsureLink();
    AgentLink& second = fixture.session->EnsureLink();
    AgentLink& third = fixture.session->EnsureLink();
    EXPECT_EQ(&first, &second);
    EXPECT_EQ(&second, &third);
    EXPECT_EQ(fixture.session->spawn_count(), 1);
    EXPECT_EQ(fixture.record->spawned, 1);
    EXPECT_EQ(fixture.record->alive, 1);
    EXPECT_TRUE(fixture.session->running());
    // The link is the agent's own: its answer travels as the reply, not a placeholder.
    const AgentFrame reply = third.Call(MakeAgentRequest(AgentOp::Launch, 7));
    EXPECT_EQ(reply.request_id, 7u);
    EXPECT_EQ(reply.status, AgentStatus::Ok);
    ASSERT_EQ(reply.fields.size(), 1u);
    EXPECT_EQ(reply.fields[0], 4321);
    EXPECT_TRUE(fixture.log.empty()) << Joined(fixture.log);
}

// The session's stop is the agent's end, once: the link is released (which is AgentHost's destructor: pipe closed, exit
// waited for, job terminated) and a route that asks afterwards is answered instead of being handed a new process.
TEST(WebUiAgentSession, StoppingTheSessionStopsTheOneAgentItStarted) {
    SessionFixture fixture;
    (void)fixture.session->EnsureLink();
    ASSERT_EQ(fixture.record->alive, 1);
    fixture.session->Stop();
    EXPECT_EQ(fixture.record->alive, 0);
    EXPECT_EQ(fixture.record->destroyed, 1);
    EXPECT_FALSE(fixture.session->running());
    // One line that says who ended the agent; the agent's own exit line says what happened.
    ASSERT_EQ(fixture.log.size(), 1u) << Joined(fixture.log);
    EXPECT_EQ(fixture.log[0].find("[WebUI.Agent] stopping the agent with the session"), 0u) << fixture.log[0];
    // Idempotent, and final: a second Stop is nothing, and a route that asks afterwards gets the seam's refusal.
    fixture.session->Stop();
    EXPECT_EQ(fixture.record->destroyed, 1);
    const AgentFrame reply = fixture.session->EnsureLink().Call(MakeAgentRequest(AgentOp::OpenForRead, 3));
    EXPECT_EQ(reply.status, AgentStatus::Unavailable);
    EXPECT_EQ(fixture.record->spawned, 1);
    EXPECT_EQ(fixture.session->spawn_count(), 1);
}

// A start that refuses is not a missing feature: the routes get a NoAgentLink carrying the reason, so the page reads
// why this tray has no agent instead of the seam's generic sentence, and nothing is retried behind the tray's back.
TEST(WebUiAgentSession, AFailedStartBecomesTheSentenceARouteAnswers) {
    SessionFixture fixture(kRefusal);
    AgentLink& link = fixture.session->EnsureLink();
    EXPECT_FALSE(fixture.session->running());
    EXPECT_EQ(fixture.record->spawned, 1);
    EXPECT_EQ(fixture.record->alive, 0);

    // The route that was waiting for it (frontend/webui/webui_launch.cpp): an elevated tray hands the launch to this
    // link, and the answer is Unavailable - the router's 501 - with the session's sentence rather than a generic one.
    LaunchOptions options{[] { return TrayIntegrity::Elevated; }};
    options.agent = &link;
    const CommandResult result = LaunchTarget(options, "C:\\Games\\game.exe");
    EXPECT_EQ(result.outcome, CommandOutcome::Unavailable);
    EXPECT_NE(result.message, "The desktop-user agent is not running.") << "a refused start must say why it refused";
    EXPECT_NE(result.message.find("could not be started"), std::string::npos) << result.message;
    EXPECT_NE(result.message.find("the desktop shell's user could not be read"), std::string::npos) << result.message;

    // A refusal with no reason at all still yields a sentence the page can show.
    AgentSession silent([](std::string&) -> std::unique_ptr<AgentLink> { return nullptr; });
    LaunchOptions no_reason{[] { return TrayIntegrity::Elevated; }};
    no_reason.agent = &silent.EnsureLink();
    const CommandResult bare = LaunchTarget(no_reason, "C:\\Games\\game.exe");
    EXPECT_EQ(bare.outcome, CommandOutcome::Unavailable);
    EXPECT_EQ(bare.message, "The desktop-user agent could not be started.");

    // One attempt per session, and one warning line naming the reason - a start that failed is not retried by a route.
    EXPECT_EQ(fixture.record->spawned, 1);
    (void)fixture.session->EnsureLink();
    EXPECT_EQ(fixture.record->spawned, 1);
    EXPECT_EQ(fixture.session->spawn_count(), 1);
    ASSERT_EQ(fixture.log.size(), 1u) << Joined(fixture.log);
    EXPECT_EQ(fixture.log[0].find("[WebUI.Agent] the agent did not start, this session has none:"), 0u)
        << fixture.log[0];
}

// The session is a per-session object, not a per-tray one: the next session after a stop is a fresh one and starts its
// own agent. This is what WebUiController::EnsureStarted builds after it released the finished session.
TEST(WebUiAgentSession, TheNextSessionStartsItsOwnAgent) {
    SessionFixture first;
    (void)first.session->EnsureLink();
    first.session->Stop();
    SessionFixture second;
    (void)second.session->EnsureLink();
    EXPECT_EQ(first.record->spawned, 1);
    EXPECT_EQ(second.record->spawned, 1);
    EXPECT_TRUE(second.session->running());
    EXPECT_EQ(second.record->alive, 1);
}

// The agent receives its roots once, on its command line, so a folder changed in the settings would stay outside what it
// may touch until the session ended: the Library and Benchmarks pages would refuse the folder the person just picked.
// With a probe, the session compares the settings' roots before each call and replaces the agent when they differ -
// behind the same link a route already holds. Revert: the second call reaches the agent started with the old folders.
TEST(WebUiAgentSession, AFolderChangeReplacesTheAgentBehindTheSameLink) {
    auto record = std::make_shared<SpawnRecord>();
    std::vector<std::string> log;
    auto roots = std::make_shared<std::vector<std::string>>(std::vector<std::string>{"D:\\Videos"});
    AgentSession session(
        MakeSpawn(record), [&log](int32_t, const std::string& line) { log.push_back(line); },
        [roots] { return *roots; });
    AgentLink& link = session.EnsureLink();
    EXPECT_EQ(link.Call(MakeAgentRequest(AgentOp::Launch, 1)).status, AgentStatus::Ok);
    EXPECT_EQ(record->spawned, 1) << "the same folders are the same agent";

    *roots = {"D:\\Videos", "E:\\Replays"};
    EXPECT_EQ(link.Call(MakeAgentRequest(AgentOp::Launch, 2)).status, AgentStatus::Ok);
    EXPECT_EQ(record->spawned, 2);
    EXPECT_EQ(record->destroyed, 1) << "the agent with the old folders ended";
    EXPECT_EQ(record->alive, 1);
    EXPECT_EQ(&session.EnsureLink(), &link) << "the link a route holds stays the session's";
    ASSERT_EQ(log.size(), 1u) << Joined(log);
    EXPECT_NE(log[0].find("[WebUI.Agent] the settings name other folders (1 roots, now 2)"), std::string::npos)
        << log[0];
    EXPECT_EQ(log[0].find("Replays"), std::string::npos) << "the line carries counts, never the person's folders";

    // A stopped session stays stopped whatever the settings say.
    session.Stop();
    *roots = {"F:\\Elsewhere"};
    EXPECT_EQ(link.Call(MakeAgentRequest(AgentOp::Launch, 3)).status, AgentStatus::Unavailable);
    EXPECT_EQ(record->spawned, 2);
}

// A start that refused is not retried because the folders changed: the refusal's reason (an elevated tray that could not
// name the desktop user) has nothing to do with them, and a retry per call would be a spawn loop.
TEST(WebUiAgentSession, AFolderChangeDoesNotRetryARefusedStart) {
    auto record = std::make_shared<SpawnRecord>();
    auto roots = std::make_shared<std::vector<std::string>>(std::vector<std::string>{"D:\\Videos"});
    AgentSession session(MakeSpawn(record, kRefusal), {}, [roots] { return *roots; });
    AgentLink& link = session.EnsureLink();
    *roots = {"E:\\Replays"};
    EXPECT_EQ(link.Call(MakeAgentRequest(AgentOp::Launch, 1)).status, AgentStatus::Unavailable);
    EXPECT_EQ(record->spawned, 1);
}

// The roots the agent may act on are this unit's decision, not the controller's (plan section 8, "Path confinement").
// What the agent may touch is a security decision, so the empty filter, the dedupe and the config_path exclusion each
// get a row here instead of living in a namespace the suite cannot reach.

// A folder the settings left empty is not a root. The runtime means its own default by "", and a root of "" confines
// nothing: it would make the agent refuse every path over a folder nobody named. The order is the runtime's.
TEST(WebUiAgentSession, AnEmptyFolderIsNotARoot) {
    const std::vector<std::string> roots = ResolveAgentRoots([](AgentResolvedPaths& out) {
        out.output_dir = "D:\\Capture";
        out.benchmark_dir = "D:\\Bench";
        return true;
    });
    ASSERT_EQ(roots.size(), 2u) << Joined(roots);
    EXPECT_EQ(roots[0], "D:\\Capture");
    EXPECT_EQ(roots[1], "D:\\Bench");
    for (const std::string& root : roots)
        EXPECT_FALSE(root.empty()) << "an empty root confines nothing, so it must not travel";
}

// An exact duplicate travels once, and it is the first occurrence that stays, whatever the distance: two roots for one
// folder read like two folders, and a launch line with the same root twice makes the agent's own root walk compare it
// against itself. The duplicates here are not adjacent, so a dedupe that only looks at the previous root fails too.
TEST(WebUiAgentSession, AnExactDuplicateRootTravelsOnce) {
    const std::vector<std::string> roots = ResolveAgentRoots([](AgentResolvedPaths& out) {
        out.output_dir = "D:\\Capture";
        out.replay_dir = "E:\\Replay";
        out.screenshot_dir = "D:\\Capture";
        out.session_log_dir = "E:\\Replay";
        return true;
    });
    ASSERT_EQ(roots.size(), 2u) << Joined(roots);
    EXPECT_EQ(roots[0], "D:\\Capture");
    EXPECT_EQ(roots[1], "E:\\Replay");
    EXPECT_EQ(std::count(roots.begin(), roots.end(), std::string("D:\\Capture")), 1);
    EXPECT_EQ(std::count(roots.begin(), roots.end(), std::string("E:\\Replay")), 1);
}

// The read itself can fail - no runtime handle, a ce_settings_get_resolved_paths that refused. The answer is no roots,
// not a guess from the folders that happened to arrive: a tray whose settings store did not answer leaves the agent
// unable to touch anything, which is AgentHost's own "admit no path" state and says so for every request. A folder is
// filled on the way to the refusal so an implementation that reads it anyway cannot pass this row.
TEST(WebUiAgentSession, ARefusedPathReadYieldsNoRoots) {
    int calls = 0;
    const std::vector<std::string> roots = ResolveAgentRoots([&calls](AgentResolvedPaths& out) {
        ++calls;
        out.output_dir = "D:\\Capture";
        out.replay_dir = "D:\\Capture";
        return false;
    });
    EXPECT_EQ(calls, 1);
    EXPECT_TRUE(roots.empty()) << Joined(roots);

    // No source at all - a controller with no runtime handle to ask - is the same answer.
    const std::vector<std::string> none = ResolveAgentRoots(AgentPathSource{});
    EXPECT_TRUE(none.empty()) << Joined(none);
}

// config_path is not a root: the agent acts in the folders, and the settings file is not one it opens files in. It
// travels in the same struct, so the exclusion is this filter's rule rather than the caller's memory.
TEST(WebUiAgentSession, TheSettingsFileIsNotAnAgentRoot) {
    const std::string settings_file = "C:\\Users\\someone\\AppData\\Roaming\\CaptureEngine\\config.ini";
    const std::vector<std::string> roots = ResolveAgentRoots([settings_file](AgentResolvedPaths& out) {
        out.output_dir = "D:\\Capture";
        out.replay_dir = "D:\\Replay";
        out.config_path = settings_file;
        return true;
    });
    ASSERT_EQ(roots.size(), 2u) << Joined(roots);
    EXPECT_EQ(std::count(roots.begin(), roots.end(), settings_file), 0)
        << "the settings file must never confine the agent";
}

// One server over the in-memory transport, so the idle close is driven by the injected clock instead of a minute of
// waiting. `on_session_end` is what WebUiController::EnsureStarted hands the server.
struct ServerFixture {
    FakeTransport transport;
    FakeRuntime runtime;
    MemoryPreferencesStore preferences;
    AssetBundle assets;
    std::string error;
    bool started = false;
    std::unique_ptr<WebUiServer> server;

    explicit ServerFixture(WebUiServerConfig config) {
        if (!assets.Parse(PackBundleForTest({{"index.html", "<html>shell</html>"}}), error))
            return;
        config.app_version = "1.2.3";
        server = std::make_unique<WebUiServer>(transport, runtime, preferences, assets, FixedRandom(),
                                               [](int32_t, const std::string&) {}, config);
        started = server->Start(error);
    }
};

// The idle timer ends the session without the tray thread: the agent must end there too, or a closed page leaves a
// process behind until the tray exits. This is the row a regression to "only WebUiController::Stop stops it" fails.
TEST(WebUiAgentSession, TheServersIdleCloseEndsTheAgentWithTheSession) {
    SessionFixture fixture;
    (void)fixture.session->EnsureLink();
    ASSERT_EQ(fixture.record->alive, 1);

    WebUiServerConfig config;
    config.idle_timeout_ms = 1000;
    config.on_session_end = [&fixture] { fixture.session->Stop(); };
    ServerFixture server(config);
    ASSERT_TRUE(server.started) << server.error;

    server.server->RunOnce(1000, 0);
    EXPECT_EQ(server.server->phase(), WebUiPhase::IdleCountdown);
    server.server->RunOnce(1999, 0);
    EXPECT_TRUE(server.server->running());
    EXPECT_EQ(fixture.record->alive, 1) << "a session that is still counting down still has its agent";

    server.server->RunOnce(2000, 0);
    EXPECT_EQ(server.server->phase(), WebUiPhase::Closed);
    EXPECT_FALSE(server.server->running());
    EXPECT_EQ(fixture.record->destroyed, 1);
    EXPECT_EQ(fixture.record->alive, 0);
    EXPECT_FALSE(fixture.session->running());
    // The session that was ended answers a route that still asks instead of dangling.
    EXPECT_EQ(fixture.session->EnsureLink().Call(MakeAgentRequest(AgentOp::Launch, 1)).status,
              AgentStatus::Unavailable);
}

// The other direction, and the reason the controller stops the server before the agent: a Stop() on the tray thread
// does not use the hook, so the caller owns that order and no loop thread is still serving when the agent goes.
TEST(WebUiAgentSession, ATrayStopDoesNotUseTheServersOwnHook) {
    int ended = 0;
    WebUiServerConfig config;
    config.on_session_end = [&ended] { ++ended; };
    ServerFixture server(config);
    ASSERT_TRUE(server.started) << server.error;
    server.server->RunOnce(1000, 0);
    server.server->Stop();
    EXPECT_EQ(ended, 0);
    EXPECT_FALSE(server.server->running());
}

}  // namespace
