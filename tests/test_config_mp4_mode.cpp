#include "test_config_shared.h"

#include "common/config/config_schema.h"

// [Output] mp4_mode: hybrid unless the file says otherwise, and the switch it replaced (fragmented_mp4) changes
// nothing: every config.ini was created with fragmented_mp4=false, so that line is no choice of regular files.
using ce::config::Mp4Mode;

namespace {

bool ReportsUnknownKeys(const ConfigDiagnostics& diagnostics) {
    for (const ConfigDiagnostic& entry : diagnostics.entries) {
        if (entry.kind == ConfigDiagnosticKind::kUnknownKey)
            return true;
    }
    return false;
}

}  // namespace

TEST_F(ConfigTest, Mp4ModeIsHybridByDefault) {
    WriteConfig("[Output]\ncontainer=mp4\n");
    AppConfig config;
    LoadConfig(tempConfigFile, config);
    EXPECT_EQ(config.video.mp4Mode, Mp4Mode::kHybrid);
}

TEST_F(ConfigTest, Mp4ModeParsesEveryModeAndFallsBackToHybrid) {
    const struct {
        const char* text;
        Mp4Mode mode;
    } cases[] = {{"hybrid", Mp4Mode::kHybrid},         {"regular", Mp4Mode::kRegular},
                 {"Fragmented", Mp4Mode::kFragmented}, {"REGULAR", Mp4Mode::kRegular},
                 {"true", Mp4Mode::kHybrid},           {"", Mp4Mode::kHybrid}};
    for (const auto& entry : cases) {
        SCOPED_TRACE(entry.text);
        WriteConfig(std::string("[Output]\nmp4_mode=") + entry.text + "\n");
        AppConfig config;
        LoadConfig(tempConfigFile, config);
        EXPECT_EQ(config.video.mp4Mode, entry.mode);
    }
}

TEST_F(ConfigTest, TheReplacedFragmentedSwitchIsAcceptedAndChangesNothing) {
    for (const char* value : {"false", "true"}) {
        SCOPED_TRACE(value);
        WriteConfig(std::string("[Output]\nfragmented_mp4=") + value + "\n");
        AppConfig config;
        ConfigDiagnostics diagnostics;
        LoadConfig(tempConfigFile, config, "", &diagnostics);
        EXPECT_EQ(config.video.mp4Mode, Mp4Mode::kHybrid);
        EXPECT_FALSE(ReportsUnknownKeys(diagnostics)) << "an old config.ini is not reported for its own default line";

        WriteConfig(std::string("[Output]\nfragmented_mp4=") + value + "\nmp4_mode=regular\n");
        LoadConfig(tempConfigFile, config);
        EXPECT_EQ(config.video.mp4Mode, Mp4Mode::kRegular);
    }
}

// The media engine is only told about a config that differs from its own.
TEST_F(ConfigTest, AChangedMp4ModeMakesTheVideoConfigDiffer) {
    WriteConfig("[Output]\ncontainer=mp4\n");
    AppConfig before;
    LoadConfig(tempConfigFile, before);
    AppConfig after;
    LoadConfig(tempConfigFile, after);
    EXPECT_TRUE(before.video == after.video);
    WriteConfig("[Output]\ncontainer=mp4\nmp4_mode=regular\n");
    LoadConfig(tempConfigFile, after);
    EXPECT_FALSE(before.video == after.video);
}

TEST(ConfigSchemaMp4ModeTest, DependsOnMp4OrMovContainer) {
    const ce::config::SchemaEntry* entry = ce::config::FindSchemaEntry("Output", "mp4_mode");
    ASSERT_NE(entry, nullptr);
    ASSERT_NE(entry->depends_on.key, nullptr);
    EXPECT_STREQ(entry->depends_on.key, "Output.container");
    ASSERT_EQ(entry->depends_on.value_count, 2u);
    EXPECT_STREQ(entry->depends_on.values[0], "mp4");
    EXPECT_STREQ(entry->depends_on.values[1], "mov");
    ASSERT_EQ(entry->value_count, 3u);
    for (size_t i = 0; i < entry->value_count; ++i) {
        Mp4Mode mode = Mp4Mode::kHybrid;
        EXPECT_TRUE(ce::config::ParseMp4Mode(entry->values[i], &mode)) << entry->values[i];
        EXPECT_STREQ(ce::config::Mp4ModeName(mode), entry->values[i]);
    }
    EXPECT_TRUE(ce::config::ParseMp4Mode("hybrid", nullptr));
    EXPECT_FALSE(ce::config::ParseMp4Mode("invalid", nullptr));
}
