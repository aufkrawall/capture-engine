#include "test_config_shared.h"

#include "common/config/config_schema.h"

// [Output] fragmented_mp4 (libcengine 11, part 3): off by default, because a fragmented file cannot state its exact
// end; on writes mp4/mov in fragments of about a second so an interrupted recording stays repairable.
TEST_F(ConfigTest, FragmentedMp4IsOffByDefault) {
    WriteConfig("[Output]\ncontainer=mp4\n");
    AppConfig config;
    LoadConfig(tempConfigFile, config);
    EXPECT_FALSE(config.video.fragmentedMp4);
}

TEST_F(ConfigTest, FragmentedMp4ParsesAsABool) {
    AppConfig config;
    WriteConfig("[Output]\nfragmented_mp4=true\n");
    LoadConfig(tempConfigFile, config);
    EXPECT_TRUE(config.video.fragmentedMp4);
    WriteConfig("[Output]\nfragmented_mp4=off\n");
    LoadConfig(tempConfigFile, config);
    EXPECT_FALSE(config.video.fragmentedMp4);
}

// The media engine is only told about a config that differs from its own.
TEST_F(ConfigTest, AChangedFragmentedSwitchMakesTheVideoConfigDiffer) {
    AppConfig before;
    AppConfig after;
    WriteConfig("[Output]\ncontainer=mp4\n");
    LoadConfig(tempConfigFile, before);
    LoadConfig(tempConfigFile, after);
    EXPECT_TRUE(before.video == after.video);
    WriteConfig("[Output]\ncontainer=mp4\nfragmented_mp4=true\n");
    LoadConfig(tempConfigFile, after);
    EXPECT_FALSE(before.video == after.video);
}

TEST(ConfigSchemaFragmentedMp4Test, DependsOnMp4OrMovContainer) {
    const ce::config::SchemaEntry* entry = ce::config::FindSchemaEntry("Output", "fragmented_mp4");
    ASSERT_NE(entry, nullptr);
    ASSERT_NE(entry->depends_on.key, nullptr);
    EXPECT_STREQ(entry->depends_on.key, "Output.container");
    ASSERT_EQ(entry->depends_on.value_count, 2u);
    EXPECT_STREQ(entry->depends_on.values[0], "mp4");
    EXPECT_STREQ(entry->depends_on.values[1], "mov");
}
