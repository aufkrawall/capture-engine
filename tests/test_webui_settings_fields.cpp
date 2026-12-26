// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The fields of the settings pages: whether a person can tell what to type into them (llm-wiki/webui.md).
//
// A field that shows a file's own spelling ("125Mbps", "default") leaves open whether a plain number would do, and the
// loaders answer a wrong guess with a silent default. So a number field never opens on a word, a word is never typed,
// and every spelling that is not plain has a `format` whose rule the page knows (assets/js/value_formats.js, run by
// tools/tests/test_webui_value_formats.py). tests/test_webui_settings_layout.cpp holds the rest of the layout.
#include "common/config/config_schema.h"
#include "frontend/webui/webui_layout.h"
#include "mediaengine/video/video_encoder_options.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "source_fragment_reader.h"
#include "video_encoder_options_test_support.h"

namespace {

using ce::config::SchemaEntry;
using ce::config::SchemaType;
using ce::frontend::webui::LayoutCard;
using ce::frontend::webui::LayoutPage;
using ce::frontend::webui::LayoutRow;
using ce::frontend::webui::LayoutTab;
using ce::frontend::webui::LayoutWidget;
using ce::frontend::webui::OmittedLayoutWord;
using ce::frontend::webui::SettingsLayout;

std::string ReadAsset(const char* relative) {
    return ce::test_source::ReadFile(std::filesystem::current_path() / "frontend/webui/assets" / relative);
}

const SchemaEntry* SchemaOf(const std::string& key) {
    const size_t dot = key.find('.');
    return ce::config::FindSchemaEntry(std::string_view(key).substr(0, dot), std::string_view(key).substr(dot + 1));
}

bool IsWord(std::string_view value) {
    return value == "auto" || value == "default" || value == "off";
}

class SettingsFieldsTest : public ::testing::Test {
protected:
    void SetUp() override {
        const std::string text = ReadAsset("layout/settings_layout.json");
        ASSERT_FALSE(text.empty());
        std::string error;
        ASSERT_TRUE(layout_.Parse(text, error)) << error;
    }

    void EachRow(const std::function<void(const LayoutRow&)>& visit) const {
        for (const LayoutPage& page : layout_.pages())
            for (const LayoutTab& tab : page.tabs)
                for (const LayoutCard& card : tab.cards)
                    for (const LayoutRow& row : card.rows)
                        visit(row);
    }

    SettingsLayout layout_;
};

// One row around the members a case is about.
std::string OneRow(const std::string& members, const std::string& root = "") {
    return "{" + root + R"("pages":[{"id":"p","label":"P","icon":"i","tabs":[{"id":"t","label":"T","cards":[)"
           R"({"id":"c","title":"C","rows":[{"key":"Video.bitrate","tier":"basic","label":"L","help":"H.",)" +
           members + "}]}]}]}]}";
}

}  // namespace

TEST_F(SettingsFieldsTest, ANumberFieldNeverHoldsAWordOrAnUnnamedSpelling) {
    size_t checked = 0;
    EachRow([&checked](const LayoutRow& row) {
        if (row.widget != LayoutWidget::kNumber && row.widget != LayoutWidget::kSlider)
            return;
        const SchemaEntry* entry = SchemaOf(row.key);
        if (entry == nullptr)
            return;  // a key the schema describes under another section's name
        SCOPED_TRACE(row.key);
        ++checked;
        const bool numeric = entry->type == SchemaType::kInt || entry->type == SchemaType::kFloatText;
        EXPECT_TRUE(numeric || !row.format.empty()) << "a text setting needs a format to be a number on the page";
        EXPECT_FALSE(IsWord(entry->default_text ? entry->default_text : "")) << "use a choice row";
    });
    EXPECT_GT(checked, 30u);
}

TEST_F(SettingsFieldsTest, NobodyTypesAWordTheRuntimeReserves) {
    EachRow([](const LayoutRow& row) {
        if (row.widget != LayoutWidget::kText || row.key == "FaceCamera.device")
            return;  // the camera row is a list of the detected cameras
        SCOPED_TRACE(row.key);
        const SchemaEntry* entry = SchemaOf(row.key);
        ASSERT_NE(nullptr, entry);
        EXPECT_FALSE(IsWord(entry->default_text ? entry->default_text : "")) << "use a choice row";
    });
}

TEST_F(SettingsFieldsTest, EveryFormatHasARuleOnThePage) {
    const std::string rules = ReadAsset("js/value_formats.js");
    ASSERT_FALSE(rules.empty());
    size_t formatted = 0;
    EachRow([&](const LayoutRow& row) {
        if (row.format.empty())
            return;
        ++formatted;
        const bool known = rules.find("'" + row.format + "'") != std::string::npos ||
                           rules.find(row.format + ": function") != std::string::npos;
        EXPECT_TRUE(known) << row.key << " uses the format '" << row.format << "', which js/value_formats.js ignores";
    });
    EXPECT_GT(formatted, 50u);
}

// B-frames and what may refer to them are everyday encoder choices: no row of them waits behind the Advanced switch.
TEST_F(SettingsFieldsTest, BFramesAndTheirReferenceModeAreNoAdvancedSettings) {
    for (const char* key : {"Video.b_frames", "NVENC.b_ref_mode", "AMF.b_ref_mode"}) {
        const LayoutRow* row = layout_.FindRow(key);
        ASSERT_NE(nullptr, row) << key;
        EXPECT_FALSE(row->expert) << key;
    }
    const LayoutRow* reference = layout_.FindRow("NVENC.b_ref_mode");
    for (const char* value : {"auto", "disabled", "middle", "each"})
        EXPECT_NE(value, reference->LabelFor(value)) << value << " has no words";
}

// The two fields of the report this rule comes from, and the condition that hides a depth no codec reads.
TEST_F(SettingsFieldsTest, BitrateIsANumberAndBitDepthIsAList) {
    for (const char* key : {"Video.bitrate", "Video.max_bitrate"}) {
        const LayoutRow* row = layout_.FindRow(key);
        ASSERT_NE(nullptr, row) << key;
        EXPECT_EQ(LayoutWidget::kNumber, row->widget) << key;
        EXPECT_EQ("bitrate", row->format) << key;
        EXPECT_EQ("Mbps", row->unit) << key;
        EXPECT_FALSE(row->expert) << key << " is looked for by everyone who sets a bitrate";
    }
    const LayoutRow* depth = layout_.FindRow("Audio.bit_depth");
    ASSERT_NE(nullptr, depth);
    EXPECT_EQ(LayoutWidget::kSelect, depth->widget);
    EXPECT_EQ("16-bit", depth->LabelFor("16"));
    ASSERT_EQ("Audio.codec", depth->depends_on_key);
    const LayoutRow* codec = layout_.FindRow(depth->depends_on_key);
    ASSERT_NE(nullptr, codec) << "the condition is on no page";
    for (const std::string& value : depth->depends_on_values)
        EXPECT_NE(value, codec->LabelFor(value)) << value << " is no codec the page offers";
    // ALAC carries 16 and 24 bits per sample, so the list withholds the 32 bits its encoder would rewrite in silence
    // (mediaengine/audio/audio_encoder_internal.h), and the row carries the sentence that says what it writes instead.
    const OmittedLayoutWord* withheld = depth->Omitted("alac", "32");
    ASSERT_NE(nullptr, withheld) << "ALAC is offered a 32-bit mode that it has no way to write";
    EXPECT_NE(std::string::npos, withheld->sentence.find("24-bit")) << withheld->sentence;
    EXPECT_EQ(nullptr, depth->Omitted("flac", "32")) << "FLAC writes 32 bits per sample";
    EXPECT_EQ(nullptr, depth->Omitted("pcm", "32"));
    EXPECT_EQ(nullptr, depth->Omitted("alac", "24"));
    EXPECT_EQ(nullptr, depth->Omitted("alac", "16"));
    // The one thing the list cannot say itself: the 32-bit option of PCM is float, of FLAC integer.
    EXPECT_NE(std::string::npos, depth->help.find("float")) << depth->help;
    const LayoutRow* preset = layout_.FindRow("DLSS.dlss_sr_preset");
    ASSERT_NE(nullptr, preset);
    EXPECT_EQ(27u, preset->value_labels.size()) << "the shared set reached the row";
}

// Scaling quality and sharpness do nothing while scaling is off, which the schema states, or while the recording keeps its
// native size, which the layout adds: a size can be any WxH, so the condition names the one value that hides the rows.
TEST_F(SettingsFieldsTest, ScalingRowsWaitForASizeThatIsScaled) {
    for (const char* key : {"output_resolution", "quality", "sharpness"}) {
        SCOPED_TRACE(key);
        const ce::config::SchemaEntry* entry = ce::config::FindSchemaEntry("VideoScaling", key);
        ASSERT_NE(nullptr, entry);
        EXPECT_STREQ("VideoScaling.enabled", entry->depends_on.key);
        ASSERT_EQ(1u, entry->depends_on.value_count);
        EXPECT_STREQ("true", entry->depends_on.values[0]);
    }
    const LayoutRow* size = layout_.FindRow("VideoScaling.output_resolution");
    ASSERT_NE(nullptr, size);
    EXPECT_NE("native", size->LabelFor("native")) << "the value that hides the rows is the one the list offers";
    for (const char* key : {"VideoScaling.quality", "VideoScaling.sharpness"}) {
        SCOPED_TRACE(key);
        const LayoutRow* row = layout_.FindRow(key);
        ASSERT_NE(nullptr, row);
        EXPECT_EQ("VideoScaling.output_resolution", row->depends_on_key);
        EXPECT_TRUE(row->depends_on_values.empty());
        EXPECT_EQ(std::vector<std::string>{"native"}, row->depends_on_except);
    }
}

// A constant bitrate and the constant quality and quantizer modes ignore the maximum, as AddRateControlOptions says for
// every vendor (mediaengine/video/video_encoder_options_bitrate.cpp, video_encoder_backend_options.cpp).
TEST_F(SettingsFieldsTest, TheMaximumBitrateIsShownWhereTheEncoderReadsIt) {
    const LayoutRow* row = layout_.FindRow("Video.max_bitrate");
    ASSERT_NE(nullptr, row);
    EXPECT_EQ("Video.rate_control", row->depends_on_key);
    EXPECT_TRUE(row->depends_on_values.empty());
    EXPECT_EQ((std::vector<std::string>{"CBR", "CQP", "constqp", "HQCBR", "ICQ"}), row->depends_on_except);
}

// The page offers exactly the rate controls the media engine takes from each encoder: a mode it refuses fails the
// recording, and one it takes but the page leaves out could not be chosen.
TEST_F(SettingsFieldsTest, EachEncoderIsOfferedTheRateControlsItHas) {
    const LayoutRow* row = layout_.FindRow("Video.rate_control");
    ASSERT_NE(nullptr, row);
    ASSERT_EQ(4u, row->encoder_values.size());
    for (const auto& [family, offered] : row->encoder_values) {
        for (const char* codec : {"h264_", "hevc_", "av1_"}) {
            const std::string encoder = codec + family;
            const VideoConfig base = ce::video::option_test::MakeBaseVideoConfig(encoder);
            const ce::video::EncoderOptionPlan usual = ce::video::BuildEncoderOptionPlan(base, false, "420", false);
            for (const auto& label : row->value_labels) {
                SCOPED_TRACE(encoder + " " + label.first);
                VideoConfig config = base;
                config.rateControl = label.first;
                const ce::video::EncoderOptionPlan plan =
                    ce::video::BuildEncoderOptionPlan(config, false, "420", false);
                if (family == "mf") {
                    // It reads [MediaFoundation] rate_control instead, so this one changes nothing and has no row.
                    EXPECT_TRUE(offered.empty());
                    EXPECT_TRUE(plan.errors.empty());
                    EXPECT_EQ(usual.bitRate, plan.bitRate);
                    EXPECT_EQ(usual.maxBitRate, plan.maxBitRate);
                    EXPECT_EQ(usual.generatedOptions.size(), plan.generatedOptions.size());
                    continue;
                }
                const bool listed = std::find(offered.begin(), offered.end(), label.first) != offered.end();
                EXPECT_EQ(listed, plan.errors.empty()) << (plan.errors.empty() ? "" : plan.errors.front());
            }
        }
    }
}

// The options that can push an encoder over its limit beside a demanding game say so while they are on, and only then.
TEST_F(SettingsFieldsTest, OptionsThatLoadTheGpuSaySoWhileTheyAreOn) {
    std::vector<std::string> noted;
    EachRow([&](const LayoutRow& row) {
        if (row.load_note.empty())
            return;
        SCOPED_TRACE(row.key);
        noted.push_back(row.key);
        EXPECT_LE(row.load_note.size(), 200u) << "it stands under the row all the time";
        EXPECT_EQ('.', row.load_note.back()) << "a note is made of sentences";
        for (const char c : row.load_note) {
            EXPECT_GE(static_cast<unsigned char>(c), 0x20u) << "no control characters";
            EXPECT_LE(static_cast<unsigned char>(c), 0x7Eu) << "ASCII only";
        }
        const SchemaEntry* entry = SchemaOf(row.key);
        ASSERT_NE(nullptr, entry);
        const std::string initial = entry->default_text ? entry->default_text : "";
        EXPECT_NE(row.load_note_off.end(), std::find(row.load_note_off.begin(), row.load_note_off.end(), initial))
            << "a fresh install would warn about its own default '" << initial << "'";
    });
    std::sort(noted.begin(), noted.end());
    EXPECT_EQ((std::vector<std::string>{"AMF.lookahead", "AMF.temporal_aq", "NVENC.lookahead", "NVENC.multipass",
                                        "QuickSync.lookahead", "Streaming.b_frames", "Video.b_frames"}),
              noted);
}

// What the page writes for a bitrate is what the encoder reads (storedBitrate in js/value_formats.js).
TEST(SettingsFieldSpelling, TheEncoderReadsEveryBitrateThePageWrites) {
    const struct {
        const char* stored;
        int64_t bps;
    } cases[] = {{"125Mbps", 125000000}, {"12500kbps", 12500000}, {"1234567bps", 1234567}, {"0", 0}, {"125", 125}};
    for (const auto& item : cases) {
        int64_t bps = -1;
        std::string error;
        EXPECT_TRUE(ce::video::ParseBitrateString(item.stored, &bps, &error)) << item.stored << ": " << error;
        EXPECT_EQ(item.bps, bps) << item.stored;
    }
    for (const char* refused : {"50M", "12.5Mbps", "fast"}) {
        int64_t bps = 0;
        std::string error;
        EXPECT_FALSE(ce::video::ParseBitrateString(refused, &bps, &error)) << refused;
    }
}

TEST(SettingsFieldDocument, RefusesAFieldItCannotShow) {
    SettingsLayout layout;
    std::string error;
    ASSERT_TRUE(layout.Parse(OneRow(R"("widget":"choice","unit":"ms","min":"1","start":"10",)"
                                    R"("value_labels":{"auto":"Automatic"})"), error)) << error;
    EXPECT_EQ("10", layout.FindRow("Video.bitrate")->start);
    ASSERT_TRUE(layout.Parse(OneRow(R"("widget":"select","value_labels":"words")",
                                    R"("value_sets":{"words":{"a":"First"}},)"), error)) << error;
    EXPECT_EQ("First", layout.FindRow("Video.bitrate")->LabelFor("a"));

    const struct {
        const char* members;
        const char* named;
    } cases[] = {
        {R"("widget":"number","format":"dial")", "unknown format"},
        {R"("widget":"number","format":"color")", "cannot show"},
        {R"("widget":"text","format":"bitrate")", "cannot show"},
        {R"("widget":"choice")", "value_labels"},
        {R"("widget":"choice","format":"color","unit":"ms","value_labels":{"auto":"Automatic"})", "unit"},
        {R"("widget":"choice","start":"ten","value_labels":{"auto":"Automatic"})", "start"},
        {R"("widget":"number","start":"10")", "start"},
        {R"("widget":"select","value_labels":"missing")", "no value set"},
        {R"("widget":"number","depends_on":{"key":"Audio.codec","values":[]})", "depends_on.values"},
        {R"("widget":"number","depends_on":{"key":"codec","values":["aac"]})", "depends_on.key"},
        {R"("widget":"number","depends_on":{"key":"Audio.codec"})", "depends_on.values"},
        {R"("widget":"number","depends_on":{"key":"Audio.codec","except":[]})", "depends_on.except"},
        {R"("widget":"number","depends_on":{"key":"Audio.codec","values":["aac"],"except":["pcm"]})",
         "depends_on.except"},
        {R"("widget":"number","load_note":{"text":"Costs time."})", "load_note.off"},
        {R"("widget":"number","load_note":{"off":["0"]})", "load_note.text"},
        {R"("widget":"number","load_note":{"off":["0"],"text":"Costs time.","when":"on"})", "load_note"},
    };
    for (const auto& item : cases) {
        EXPECT_FALSE(layout.Parse(OneRow(item.members), error)) << item.members;
        EXPECT_NE(std::string::npos, error.find(item.named)) << item.members << ": " << error;
    }
}
