// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// Worker pool and async blocking-route dispatch in WebUiServer (llm-wiki/webui-plan.md section 3 "Threads").
// Deterministic synchronization via promises/futures; no sleeps or timing assumptions.
#include "frontend/webui/webui_server.h"
#include "frontend/webui/webui_worker_pool.h"

#include "frontend/agent/agent_link.h"
#include "tests/hang_limit.h"
#include "tests/webui_fakes.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

using ce::frontend::agent::AgentFrame;
using ce::frontend::agent::AgentLink;
using ce::frontend::agent::AgentOp;
using ce::frontend::agent::AgentStatus;
using ce::frontend::webui::AssetBundle;
using ce::frontend::webui::MemoryPreferencesStore;
using ce::frontend::webui::RandomBytes;
using ce::frontend::webui::WebUiPhase;
using ce::frontend::webui::WebUiServer;
using ce::frontend::webui::WebUiServerConfig;
using ce::frontend::webui::WebUiSocket;
using ce::frontend::webui::WebUiWorkerPool;
using ce::frontend::webui::WebUiWorkerPoolConfig;
using ce::frontend::webui::testing::FakeRuntime;
using ce::frontend::webui::testing::FakeTransport;
using ce::frontend::webui::testing::PackBundleForTest;

RandomBytes FixedRandom() {
    return [](uint8_t* buffer, size_t length) {
        for (size_t index = 0; index < length; ++index)
            buffer[index] = static_cast<uint8_t>(index * 5 + 11);
        return true;
    };
}

class BlockingPickFolderAgent final : public AgentLink {
public:
    std::promise<void> entered;
    std::promise<void> release;
    std::shared_future<void> entered_future = entered.get_future().share();
    std::shared_future<void> release_future = release.get_future().share();
    std::atomic<int> calls{0};

    AgentFrame Call(const AgentFrame& request) override {
        ++calls;
        if (request.op == AgentOp::PickFolder) {
            if (!entered_signaled_.exchange(true))
                entered.set_value();
            release_future.wait();
            AgentFrame reply;
            reply.request_id = request.request_id;
            reply.op = request.op;
            reply.status = AgentStatus::Ok;
            reply.fields.push_back(1);  // cancelled = 1 (clean 200 {"cancelled":true})
            return reply;
        }
        AgentFrame reply;
        reply.request_id = request.request_id;
        reply.op = request.op;
        reply.status = AgentStatus::Refused;
        reply.strings.push_back("unexpected op");
        return reply;
    }

private:
    std::atomic<bool> entered_signaled_{false};
};

struct ServerFixture {
    FakeTransport transport;
    FakeRuntime runtime;
    MemoryPreferencesStore preferences;
    AssetBundle assets;
    BlockingPickFolderAgent agent;
    std::unique_ptr<WebUiServer> server;
    std::string cookie;

    ServerFixture() {
        std::string error;
        EXPECT_TRUE(assets.Parse(PackBundleForTest({{"index.html", "<html>shell</html>"}}), error)) << error;
        runtime.paths_known = true;
        runtime.settings_paths.output_dir = "C:\\Games";
        runtime.SetAgentLink(&agent);
        WebUiServerConfig config;
        config.api_version = "2.3";
        config.app_version = "1.0.0";
        config.worker_threads = 2;
        server = std::make_unique<WebUiServer>(transport, runtime, preferences, assets, FixedRandom(), nullptr, config);
        EXPECT_TRUE(server->Start(error)) << error;
        server->StartWorkers();
        const std::string token = server->IssueBootstrapToken(100);
        const WebUiSocket auth_sock = transport.Connect();
        const std::string host = "127.0.0.1:" + std::to_string(transport.bound_port);
        transport.Deliver(auth_sock, "GET /s/" + server->session_prefix() + "/auth?token=" + token +
                                         " HTTP/1.1\r\nHost: " + host + "\r\nConnection: close\r\n\r\n");
        server->RunOnce(100, 0);
        const std::string auth_out = transport.Output(auth_sock);
        const size_t pos = auth_out.find("Set-Cookie: ce_sid=");
        EXPECT_NE(pos, std::string::npos);
        if (pos != std::string::npos) {
            const size_t start = pos + std::string("Set-Cookie: ce_sid=").size();
            const size_t end = auth_out.find(';', start);
            cookie = auth_out.substr(start, end - start);
        }
    }

    std::string MakeRequest(const char* method, const std::string& relative, bool csrf = false) const {
        const std::string host = "127.0.0.1:" + std::to_string(transport.bound_port);
        std::string req = std::string(method) + " /s/" + server->session_prefix() + relative +
                          " HTTP/1.1\r\nHost: " + host + "\r\nCookie: ce_sid=" + cookie + "\r\n";
        if (csrf) {
            req += "Origin: http://" + host + "\r\nX-CE-CSRF: " + server->csrf_token() + "\r\nContent-Length: 0\r\n";
        }
        req += "Connection: close\r\n\r\n";
        return req;
    }
};

TEST(WebUiWorkerPoolTest, RunsTasksConcurrentlyAndJoinsOnStop) {
    WebUiWorkerPool pool;
    pool.Start(WebUiWorkerPoolConfig{.thread_count = 2, .max_queue = 8});
    ASSERT_TRUE(pool.running());

    std::promise<void> first_started;
    std::promise<void> second_started;
    std::promise<void> release;
    auto release_future = release.get_future().share();
    std::atomic<int> completed{0};

    ASSERT_TRUE(pool.Submit([&]() {
        first_started.set_value();
        release_future.wait();
        ++completed;
    }));
    ASSERT_TRUE(pool.Submit([&]() {
        second_started.set_value();
        release_future.wait();
        ++completed;
    }));

    first_started.get_future().wait();
    second_started.get_future().wait();
    EXPECT_EQ(pool.Pending(), 2u);

    release.set_value();
    pool.Stop();
    EXPECT_FALSE(pool.running());
    EXPECT_EQ(completed.load(), 2);
    EXPECT_EQ(pool.Pending(), 0u);
}

TEST(WebUiWorkerPoolTest, RefusesSubmissionsWhenQueueIsFullOrStopped) {
    WebUiWorkerPool pool;
    EXPECT_FALSE(pool.Submit([]() {}));

    pool.Start(WebUiWorkerPoolConfig{.thread_count = 1, .max_queue = 1});
    std::promise<void> started;
    std::promise<void> release;
    auto release_future = release.get_future().share();

    ASSERT_TRUE(pool.Submit([&]() {
        started.set_value();
        release_future.wait();
    }));
    started.get_future().wait();
    ASSERT_TRUE(pool.Submit([]() {}));   // fills the 1-slot queue
    EXPECT_FALSE(pool.Submit([]() {}));  // refused: queue full

    release.set_value();
    pool.Stop();
    EXPECT_FALSE(pool.Submit([]() {}));
}

TEST(WebUiServerWorkersTest, BlockingRouteDoesNotFreezeFastRoutesOrIdleOut) {
    ServerFixture fixture;

    // Start a blocking folder-picker request; it runs on a worker thread.
    const WebUiSocket choose_sock = fixture.transport.Connect();
    fixture.transport.Deliver(choose_sock, fixture.MakeRequest("POST", "/api/v1/games/choose", /*csrf=*/true));
    fixture.server->RunOnce(200, 0);
    fixture.agent.entered_future.wait_for(ce::test_support::kHangLimit);
    ASSERT_EQ(fixture.agent.entered_future.wait_for(std::chrono::seconds(0)), std::future_status::ready)
        << "choose response: " << fixture.transport.Output(choose_sock);
    EXPECT_TRUE(fixture.transport.Output(choose_sock).empty()) << "worker is still blocked in pick_folder";

    // While choose is blocked, a fast status route answers immediately on the poll loop.
    const WebUiSocket status_sock = fixture.transport.Connect();
    fixture.transport.Deliver(status_sock, fixture.MakeRequest("GET", "/api/v1/status"));
    fixture.server->RunOnce(250, 0);
    const std::string status_out = fixture.transport.Output(status_sock);
    EXPECT_NE(status_out.find("200 OK"), std::string::npos) << status_out;
    EXPECT_NE(status_out.find("\"state\""), std::string::npos) << status_out;

    // Even past the normal 60 s idle window, pending worker work keeps the server active (not Closed).
    fixture.server->RunOnce(100000, 0);
    EXPECT_NE(fixture.server->phase(), WebUiPhase::Closed);

    // Release the worker and wait until it signals Wake(), then run one tick to flush the response.
    const size_t wakes_before = fixture.transport.wakes.load();
    fixture.agent.release.set_value();
    while (fixture.transport.wakes.load() == wakes_before)
        std::this_thread::yield();
    fixture.server->RunOnce(100050, 0);
    const std::string choose_out = fixture.transport.Output(choose_sock);
    EXPECT_NE(choose_out.find("200 OK"), std::string::npos) << choose_out;
    EXPECT_NE(choose_out.find("\"cancelled\":true"), std::string::npos) << choose_out;

    fixture.server->Stop();
}

TEST(WebUiServerWorkersTest, DisconnectBeforeWorkerCompletionDropsStaleResponseSafely) {
    ServerFixture fixture;

    const WebUiSocket choose_sock = fixture.transport.Connect();
    fixture.transport.Deliver(choose_sock, fixture.MakeRequest("POST", "/api/v1/games/choose", /*csrf=*/true));
    fixture.server->RunOnce(200, 0);
    fixture.agent.entered_future.wait_for(ce::test_support::kHangLimit);
    ASSERT_EQ(fixture.agent.entered_future.wait_for(std::chrono::seconds(0)), std::future_status::ready)
        << "choose response: " << fixture.transport.Output(choose_sock);

    // Peer drops the socket while the worker is still blocked.
    fixture.transport.failing_sockets.insert(choose_sock);
    const size_t wakes_before = fixture.transport.wakes.load();
    fixture.agent.release.set_value();
    while (fixture.transport.wakes.load() == wakes_before)
        std::this_thread::yield();
    fixture.server->RunOnce(250, 0);

    fixture.server->Stop();  // must join cleanly without crashing or leaving stray state
    EXPECT_EQ(fixture.agent.calls.load(), 1);
    EXPECT_TRUE(fixture.transport.Output(choose_sock).empty());
}

}  // namespace
