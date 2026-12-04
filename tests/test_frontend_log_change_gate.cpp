// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The frontend's log-on-change gate (frontend/app/log_change_gate.h): the same contract as ce::log_meter::ChangeGate,
// keyed by line, so no folded repeat is lost and a heartbeat bounds how long a steady state stays silent.
#include "frontend/app/log_change_gate.h"

#include <gtest/gtest.h>

#include <map>
#include <string>

namespace {

using ce::frontend::ChangeGate;
using ce::frontend::SuppressedNote;

TEST(FrontendChangeGate, TheFirstReportAndEveryChangeAreLogged) {
    ChangeGate gate;
    EXPECT_TRUE(gate.Observe("prefs.write", "5"));
    EXPECT_FALSE(gate.Observe("prefs.write", "5"));
    EXPECT_TRUE(gate.Observe("prefs.write", "32"));
    EXPECT_TRUE(gate.Observe("prefs.read", "5")) << "another key has its own state";
}

// The old gate reset the folded count when the value changed, so the line that ended a run never said how long it was.
TEST(FrontendChangeGate, TheLineAfterARunCarriesTheFoldedCount) {
    ChangeGate gate;
    gate.Observe("rejected", "host");
    for (int index = 0; index < 4; ++index)
        EXPECT_FALSE(gate.Observe("rejected", "host"));
    const ChangeGate::Verdict changed = gate.Observe("rejected", "origin");
    EXPECT_TRUE(changed.log);
    EXPECT_EQ(changed.suppressed, 4u);
    EXPECT_EQ(SuppressedNote(changed.suppressed), " (+4 unchanged)");
    EXPECT_EQ(SuppressedNote(0), "");
}

TEST(FrontendChangeGate, AHeartbeatLogsAnUnchangedKeyAgain) {
    ChangeGate gate(60000);
    EXPECT_TRUE(gate.Observe("host", "", 1000));
    EXPECT_FALSE(gate.Observe("host", "", 30000));
    EXPECT_FALSE(gate.Observe("host", "", 60999));
    const ChangeGate::Verdict again = gate.Observe("host", "", 61000);
    EXPECT_TRUE(again.log);
    EXPECT_EQ(again.suppressed, 2u);
    EXPECT_FALSE(gate.Observe("host", "", 61001)) << "the heartbeat counts from the line it produced";
}

// A burst that ends between heartbeats is still counted: the closing summary takes what no line carried.
TEST(FrontendChangeGate, TheClosingSummaryTakesWhatNoLineCarried) {
    ChangeGate gate(60000);
    gate.Observe("host", "", 0);
    gate.Observe("host", "", 1);
    gate.Observe("host", "", 2);
    gate.Observe("cookie", "", 3);
    std::map<std::string, uint64_t> taken;
    gate.TakeAllSuppressed([&](const std::string& key, uint64_t suppressed) { taken[key] = suppressed; });
    ASSERT_EQ(taken.size(), 1u) << "a key with nothing folded is not summarized";
    EXPECT_EQ(taken["host"], 2u);
    EXPECT_EQ(gate.TakeSuppressed("host"), 0u) << "a folded report is summarized once";
    EXPECT_EQ(gate.TakeSuppressed("unknown"), 0u);
    gate.Reset();
    EXPECT_TRUE(gate.Observe("host", "", 4)) << "a reset gate starts a new sequence";
}

}  // namespace
