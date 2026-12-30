// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "test_config_shared.h"

#include "common/config/config_schema.h"
#include "frontend/webui/webui_layout.h"
#include "source_fragment_reader.h"

// [Output] local_cache and local_cache_dir: where a recording waits for a drive that is too slow.

TEST_F(ConfigTest, TheLocalCacheIsOnAndInTheUsualFolderUnlessTheFileSaysOtherwise) {
    WriteConfig("[Output]\ncontainer=mkv\n");
    AppConfig before;
    LoadConfig(tempConfigFile, before);
    EXPECT_TRUE(before.video.localCache);
    EXPECT_TRUE(before.video.localCacheDir.empty());

    WriteConfig("[Output]\ncontainer=mkv\nlocal_cache=false\nlocal_cache_dir=D:\\Cache\n");
    AppConfig after;
    LoadConfig(tempConfigFile, after);
    EXPECT_FALSE(after.video.localCache);
    EXPECT_EQ(after.video.localCacheDir, "D:\\Cache");
    EXPECT_FALSE(before.video == after.video) << "a running media engine is only told about a config that differs";
}

// The folder also serves a drive that disconnects, so it is offered whatever the switch says.
TEST(ConfigSchemaLocalCacheTest, TheWebUiOffersBothAndTheFolderDoesNotWaitForTheSwitch) {
    ce::frontend::webui::SettingsLayout layout;
    std::string error;
    ASSERT_TRUE(layout.Parse(ce::test_source::ReadFile(std::filesystem::current_path() /
                                                       "frontend/webui/assets/layout/settings_layout.json"),
                             error))
        << error;
    const auto* toggle = layout.FindRow("Output.local_cache");
    const auto* folder = layout.FindRow("Output.local_cache_dir");
    ASSERT_NE(toggle, nullptr);
    ASSERT_NE(folder, nullptr);
    EXPECT_EQ(toggle->widget, ce::frontend::webui::LayoutWidget::kToggle);
    EXPECT_EQ(folder->widget, ce::frontend::webui::LayoutWidget::kPath);
    EXPECT_FALSE(toggle->expert);
    EXPECT_FALSE(folder->expert);
    const auto* entry = ce::config::FindSchemaEntry("Output", "local_cache_dir");
    ASSERT_NE(entry, nullptr);
    EXPECT_EQ(entry->depends_on.key, nullptr);
}
