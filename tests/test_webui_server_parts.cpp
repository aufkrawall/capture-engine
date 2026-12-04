// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The idle shutdown rule, the event-stream hub and the asset bundle format (llm-wiki/webui.md, invariant 5.5,
// 5.6 and slice 1A commit 7). Clock, send function and bundle bytes are all injected, so nothing here sleeps.
#include "frontend/webui/webui_asset_bundle.h"

#include "frontend/webui/webui_idle.h"
#include "frontend/webui/webui_sse.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace {

using ce::frontend::webui::AssetBundle;
using ce::frontend::webui::AssetEntry;
using ce::frontend::webui::IdleStateMachine;
using ce::frontend::webui::IsSafeAssetPath;
using ce::frontend::webui::SseEvent;
using ce::frontend::webui::SseHub;
using ce::frontend::webui::WebUiPhase;

TEST(WebUiIdle, AwaitsTheAuthTokenThenCountsDownAndCloses) {
    IdleStateMachine machine(60000);
    EXPECT_EQ(machine.phase(), WebUiPhase::PendingAuth);
    // A pending token disarms the timer no matter how much time passes.
    EXPECT_EQ(machine.Observe({0, true, 0}), WebUiPhase::PendingAuth);
    EXPECT_EQ(machine.Observe({120000, true, 0}), WebUiPhase::PendingAuth);
    // No token and no client: the countdown starts now.
    EXPECT_EQ(machine.Observe({120000, false, 0}), WebUiPhase::IdleCountdown);
    EXPECT_EQ(machine.idle_since_ms(), 120000);
    EXPECT_EQ(machine.RemainingMs(150000), 30000);
    EXPECT_EQ(machine.Observe({179999, false, 0}), WebUiPhase::IdleCountdown);
    EXPECT_EQ(machine.Observe({180000, false, 0}), WebUiPhase::Closed);
    // Closed is sticky.
    EXPECT_EQ(machine.Observe({180001, true, 3}), WebUiPhase::Closed);
}

TEST(WebUiIdle, AConnectedClientKeepsTheServerAlive) {
    IdleStateMachine machine(1000);
    EXPECT_EQ(machine.Observe({0, false, 1}), WebUiPhase::Active);
    EXPECT_EQ(machine.RemainingMs(0), -1);
    EXPECT_EQ(machine.Observe({5000, false, 2}), WebUiPhase::Active);
    EXPECT_EQ(machine.Observe({5001, false, 0}), WebUiPhase::IdleCountdown);
    EXPECT_EQ(machine.idle_since_ms(), 5001);
}

TEST(WebUiIdle, AReconnectResetsTheCountdown) {
    IdleStateMachine machine(1000);
    EXPECT_EQ(machine.Observe({0, false, 0}), WebUiPhase::IdleCountdown);
    EXPECT_EQ(machine.Observe({900, false, 1}), WebUiPhase::Active);
    EXPECT_EQ(machine.Observe({1000, false, 0}), WebUiPhase::IdleCountdown);
    EXPECT_EQ(machine.Observe({1900, false, 0}), WebUiPhase::IdleCountdown);
    EXPECT_EQ(machine.Observe({2000, false, 0}), WebUiPhase::Closed);
}

TEST(WebUiIdle, PhaseNamesAreStable) {
    EXPECT_STREQ(ce::frontend::webui::WebUiPhaseName(WebUiPhase::PendingAuth), "pending-auth");
    EXPECT_STREQ(ce::frontend::webui::WebUiPhaseName(WebUiPhase::Active), "active");
    EXPECT_STREQ(ce::frontend::webui::WebUiPhaseName(WebUiPhase::IdleCountdown), "idle");
    EXPECT_STREQ(ce::frontend::webui::WebUiPhaseName(WebUiPhase::Closed), "closed");
}

// A hub whose send function records frames per client, and can be told to fail for one of them.
struct RecordingHub {
    SseHub hub;
    std::vector<std::pair<uint64_t, std::string>> frames;
    std::vector<uint64_t> failing;

    RecordingHub() {
        hub.SetSendFunction([this](uint64_t client, std::string_view bytes) {
            for (uint64_t failing_client : failing) {
                if (failing_client == client)
                    return false;
            }
            frames.emplace_back(client, std::string(bytes));
            return true;
        });
    }
};

TEST(WebUiSse, FormatsEventsWithDataFields) {
    EXPECT_EQ(SseHub::FormatEvent("status", "{\"a\":1}"), "event: status\ndata: {\"a\":1}\n\n");
    // A multi-line document becomes several data fields, which the client joins with '\n'.
    EXPECT_EQ(SseHub::FormatEvent("x", "a\nb"), "event: x\ndata: a\ndata: b\n\n");
    EXPECT_EQ(SseHub::FormatPing(), ": ping\n\n");
}

TEST(WebUiSse, StatusIsCoalescedToFourPerSecond) {
    RecordingHub recording;
    ASSERT_TRUE(recording.hub.AddClient(7, 0));
    // The first frame paints the page and is never held back.
    recording.hub.Publish(SseEvent{"status", "{\"n\":1}"}, 0);
    recording.hub.Tick(0);
    ASSERT_EQ(recording.frames.size(), 1u);
    // Two samples inside the next 250 ms become one frame carrying the latest.
    recording.hub.Publish(SseEvent{"status", "{\"n\":2}"}, 100);
    recording.hub.Publish(SseEvent{"status", "{\"n\":3}"}, 200);
    recording.hub.Tick(249);
    EXPECT_EQ(recording.frames.size(), 1u);
    recording.hub.Tick(250);
    ASSERT_EQ(recording.frames.size(), 2u);
    EXPECT_EQ(recording.frames[1].second, "event: status\ndata: {\"n\":3}\n\n");
    // Nothing new: no further frame arrives just because time passed.
    recording.hub.Tick(600);
    EXPECT_EQ(recording.frames.size(), 2u);
    recording.hub.Publish(SseEvent{"status", "{\"n\":4}"}, 700);
    recording.hub.Tick(1000);
    EXPECT_EQ(recording.frames.size(), 3u);
}

// The server samples status at 4 Hz whether or not anything changed; a page that already shows the document gets
// nothing, and a page that joins later still gets the current one.
TEST(WebUiSse, AnUnchangedStatusIsNotSentAgain) {
    RecordingHub recording;
    ASSERT_TRUE(recording.hub.AddClient(7, 1000000));
    recording.hub.Publish(SseEvent{"status", "{\"n\":1}"}, 1000000);
    recording.hub.Tick(1000000);
    ASSERT_EQ(recording.frames.size(), 1u) << "a new stream gets its first frame and no ping";
    recording.hub.Publish(SseEvent{"status", "{\"n\":1}"}, 1000250);
    recording.hub.Tick(1000250);
    EXPECT_EQ(recording.frames.size(), 1u);
    EXPECT_EQ(recording.hub.statistics().status_unchanged, 1u);
    recording.hub.Publish(SseEvent{"status", "{\"n\":2}"}, 1000300);
    recording.hub.Tick(1000300);
    ASSERT_EQ(recording.frames.size(), 2u) << "an unchanged sample does not use up the window";
    ASSERT_TRUE(recording.hub.AddClient(8, 1000400));
    recording.hub.Publish(SseEvent{"status", "{\"n\":2}"}, 1000600);
    recording.hub.Tick(1000600);
    ASSERT_EQ(recording.frames.size(), 3u);
    EXPECT_EQ(recording.frames[2].first, 8u);
}

TEST(WebUiSse, NonStatusEventsGoOutImmediately) {
    RecordingHub recording;
    ASSERT_TRUE(recording.hub.AddClient(1, 0));
    recording.hub.Publish(SseEvent{"toast", "{\"text\":\"hi\"}"}, 0);
    ASSERT_EQ(recording.frames.size(), 1u);
    EXPECT_EQ(recording.frames[0].second, "event: toast\ndata: {\"text\":\"hi\"}\n\n");
}

TEST(WebUiSse, AFailedSendDropsTheClient) {
    RecordingHub recording;
    ASSERT_TRUE(recording.hub.AddClient(1, 0));
    ASSERT_TRUE(recording.hub.AddClient(2, 0));
    EXPECT_EQ(recording.hub.client_count(), 2u);
    recording.failing.push_back(1);
    recording.hub.Publish(SseEvent{"toast", "{}"}, 0);
    EXPECT_EQ(recording.hub.client_count(), 1u);
    EXPECT_EQ(recording.hub.statistics().clients_dropped, 1u);
}

TEST(WebUiSse, PingKeepsAQuietStreamOpen) {
    RecordingHub recording;
    ASSERT_TRUE(recording.hub.AddClient(3, 0));
    // A fresh stream is not pinged: the page's first status frame is its liveness signal.
    recording.hub.Tick(0);
    EXPECT_TRUE(recording.frames.empty());
    recording.hub.Tick(14999);
    EXPECT_TRUE(recording.frames.empty());
    recording.hub.Tick(15000);
    ASSERT_EQ(recording.frames.size(), 1u);
    EXPECT_EQ(recording.frames[0].second, ": ping\n\n");
    recording.hub.Tick(30000);
    EXPECT_EQ(recording.frames.size(), 2u);
}

TEST(WebUiSse, RemovingAClientStopsItsFrames) {
    RecordingHub recording;
    ASSERT_TRUE(recording.hub.AddClient(1, 0));
    recording.hub.RemoveClient(1);
    EXPECT_EQ(recording.hub.client_count(), 0u);
    recording.hub.Publish(SseEvent{"toast", "{}"}, 0);
    EXPECT_TRUE(recording.frames.empty());
}

std::string PackBundle(const std::vector<std::tuple<std::string, std::string, std::string, std::string>>& entries) {
    auto append_u32 = [](std::string& out, uint32_t value) {
        out.push_back(static_cast<char>(value & 0xFF));
        out.push_back(static_cast<char>((value >> 8) & 0xFF));
        out.push_back(static_cast<char>((value >> 16) & 0xFF));
        out.push_back(static_cast<char>((value >> 24) & 0xFF));
    };
    std::string blob = "CEWA1\n";
    append_u32(blob, static_cast<uint32_t>(entries.size()));
    for (const auto& entry : entries) {
        const std::string fields[] = {std::get<0>(entry), std::get<1>(entry), std::get<2>(entry), std::get<3>(entry)};
        for (const std::string& field : fields) {
            append_u32(blob, static_cast<uint32_t>(field.size()));
            blob.append(field);
        }
    }
    return blob;
}

TEST(WebUiAssetBundle, ParsesAPackedBundleAndFindsAssets) {
    const std::string blob = PackBundle({{"index.html", "text/html; charset=utf-8", "abc", "<html></html>"},
                                         {"styles/app.1234.css", "text/css; charset=utf-8", "def", "body{}"}});
    AssetBundle bundle;
    std::string error;
    ASSERT_TRUE(bundle.Parse(blob, error)) << error;
    EXPECT_EQ(bundle.size(), 2u);
    const AssetEntry* index = bundle.Find("index.html");
    ASSERT_NE(index, nullptr);
    EXPECT_EQ(index->bytes, "<html></html>");
    EXPECT_EQ(index->content_type, "text/html; charset=utf-8");
    EXPECT_EQ(bundle.Find("missing.html"), nullptr);
}

TEST(WebUiAssetBundle, RejectsAMalformedBundle) {
    AssetBundle bundle;
    std::string error;
    EXPECT_FALSE(bundle.Parse("NOPE", error));
    EXPECT_FALSE(error.empty());
    error.clear();
    // An empty bundle is not a UI either.
    EXPECT_FALSE(bundle.Parse(PackBundle({}), error));
    error.clear();
    // A count that promises more entries than the bytes hold.
    std::string truncated = "CEWA1\n";
    truncated.append(1, '\x02').append(3, '\0');
    EXPECT_FALSE(bundle.Parse(truncated, error));
}

TEST(WebUiAssetBundle, RefusesUnsafeNames) {
    EXPECT_FALSE(IsSafeAssetPath(""));
    EXPECT_FALSE(IsSafeAssetPath("/index.html"));
    EXPECT_FALSE(IsSafeAssetPath("..\\index.html"));
    EXPECT_FALSE(IsSafeAssetPath("../index.html"));
    EXPECT_FALSE(IsSafeAssetPath("a/../../b"));
    EXPECT_FALSE(IsSafeAssetPath("styles%2Fapp.css"));
    EXPECT_FALSE(IsSafeAssetPath("styles/"));
    EXPECT_TRUE(IsSafeAssetPath("index.html"));
    EXPECT_TRUE(IsSafeAssetPath("styles/app.1234.css"));
    EXPECT_TRUE(IsSafeAssetPath("js/..hidden.js"));
}

}  // namespace
