// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The Home page's setup list (frontend/webui/webui_health.h): amber only for what is wrong or asked for and missing.
#include "frontend/webui/webui_health.h"

#include "include/cengine/cengine.h"

#include <gtest/gtest.h>

#include <string>

namespace {

using ce::frontend::webui::DescribeHealth;
using ce::frontend::webui::HealthEntry;
using ce::frontend::webui::HealthFacts;

const HealthEntry* Find(const std::vector<HealthEntry>& rows, const std::string& id) {
    for (const HealthEntry& row : rows) {
        if (row.id == id)
            return &row;
    }
    return nullptr;
}

// Reported on a live install: an idle app showed "Capture services starting" in amber for good, because the media
// helper only runs while recording. It is not a health row at all now.
TEST(WebUiHealth, AnIdleAppWithoutTheMediaHelperIsHealthy) {
    HealthFacts facts;
    facts.runtime_ready = true;
    facts.helpers_ready = CE_HELPER_INJECT | CE_HELPER_LOGGER;
    facts.setup_known = true;
    facts.elevation_service_state = 0;
    const auto rows = DescribeHealth(facts);
    for (const HealthEntry& row : rows)
        EXPECT_TRUE(row.ok) << row.label;
    ASSERT_NE(Find(rows, "game_detection"), nullptr);
    EXPECT_EQ(Find(rows, "game_detection")->label, "Game detection running");
    EXPECT_EQ(Find(rows, "elevation_service"), nullptr) << "an optional service that is off is not a row";
    EXPECT_EQ(Find(rows, "sensor_driver"), nullptr);
}

TEST(WebUiHealth, GameDetectionIsStartingBeforeReadyAndAmberAfter) {
    HealthFacts facts;
    EXPECT_EQ(DescribeHealth(facts).front().label, "Game detection starting");
    facts.runtime_ready = true;
    const auto rows = DescribeHealth(facts);
    EXPECT_FALSE(rows.front().ok);
    EXPECT_EQ(rows.front().label, "Game detection is not running");
}

TEST(WebUiHealth, WhatTheSettingsAskForAndIsMissingIsAmber) {
    HealthFacts facts;
    facts.runtime_ready = true;
    facts.helpers_ready = CE_HELPER_INJECT;
    facts.setup_known = true;
    facts.sensor_driver_offer = true;
    facts.elevation_service_state = 0;
    facts.elevation_service_preferred = true;
    const auto rows = DescribeHealth(facts);
    ASSERT_NE(Find(rows, "sensor_driver"), nullptr);
    EXPECT_FALSE(Find(rows, "sensor_driver")->ok);
    ASSERT_NE(Find(rows, "elevation_service"), nullptr);
    EXPECT_FALSE(Find(rows, "elevation_service")->ok);
    EXPECT_EQ(Find(rows, "elevation_service")->label, "Elevation service is turned on but not installed");
}

TEST(WebUiHealth, InstalledPartsAreListedAsReady) {
    HealthFacts facts;
    facts.runtime_ready = true;
    facts.helpers_ready = CE_HELPER_INJECT | CE_HELPER_SENSORS;
    facts.setup_known = true;
    facts.sensor_driver_installed = true;
    facts.elevation_service_state = 2;
    facts.client_autostart = true;
    const auto rows = DescribeHealth(facts);
    for (const char* id : {"game_detection", "sensors", "sensor_driver", "elevation_service", "autostart"}) {
        ASSERT_NE(Find(rows, id), nullptr) << id;
        EXPECT_TRUE(Find(rows, id)->ok) << id;
    }
    EXPECT_EQ(Find(rows, "elevation_service")->label, "Elevation service running");
}

TEST(WebUiHealth, AnUnansweredSetupQueryListsOnlyTheHelpers) {
    HealthFacts facts;
    facts.runtime_ready = true;
    facts.helpers_ready = CE_HELPER_INJECT;
    facts.setup_known = false;
    facts.elevation_service_preferred = true;
    EXPECT_EQ(DescribeHealth(facts).size(), 1u);
}

}  // namespace
