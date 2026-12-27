// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// What the settings page says each encoder cannot do (`encoder_limits` in the layout) against what the media engine
// refuses. A word the engine refuses fails the recording, and one it takes but the page leaves out cannot be chosen.
// How the page applies the rules is tools/tests/test_webui_page_rules.py's part.
#include "frontend/webui/webui_layout.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <filesystem>
#include <string>
#include <vector>

#include "source_fragment_reader.h"
#include "video_encoder_options_test_support.h"

namespace {

using ce::frontend::webui::EncoderLimit;
using ce::frontend::webui::LayoutRow;
using ce::frontend::webui::SettingsLayout;
using ce::video::EncoderOptionPlan;

bool Has(const std::vector<std::string>& words, const std::string& word) {
    return std::find(words.begin(), words.end(), word) != words.end();
}

// js/encoder_rows.js names(): the family, the codec or both.
bool Names(const EncoderLimit& limit, const std::string& encoder) {
    const size_t split = encoder.find('_');
    return Has(limit.encoders, encoder) || Has(limit.encoders, encoder.substr(0, split)) ||
           Has(limit.encoders, encoder.substr(split + 1));
}

class EncoderLimitsTest : public ::testing::Test {
protected:
    void SetUp() override {
        const std::string text = ce::test_source::ReadFile(std::filesystem::current_path() /
                                                           "frontend/webui/assets/layout/settings_layout.json");
        std::string error;
        ASSERT_TRUE(layout_.Parse(text, error)) << error;
        for (const char* codec : {"h264_", "hevc_", "av1_"})
            for (const char* family : {"nvenc", "amf", "qsv", "mf"})
                encoders_.push_back(std::string(codec) + family);
        const LayoutRow* row = layout_.FindRow("Video.rate_control");
        ASSERT_NE(nullptr, row);
        for (const auto& label : row->value_labels)
            rate_controls_.push_back(label.first);
        ASSERT_GE(rate_controls_.size(), 9u);
    }

    // Whether the page leaves `word` out (or, with `advised`, warns about it) for this encoder and rate control.
    bool Limited(const char* key, const std::string& word, const std::string& encoder, const std::string& rate_control,
                 bool advised = false) const {
        const LayoutRow* row = layout_.FindRow(key);
        return row != nullptr &&
               std::any_of(row->encoder_limits.begin(), row->encoder_limits.end(), [&](const EncoderLimit& limit) {
                   return Names(limit, encoder) && Has(advised ? limit.advised : limit.values, word) &&
                          (limit.while_key.empty() || Has(limit.while_values, rate_control));
               });
    }

    static EncoderOptionPlan Plan(const std::string& encoder, const std::string& rate_control, bool ten_bit, bool hdr) {
        VideoConfig config = ce::video::option_test::MakeBaseVideoConfig(encoder);
        config.rateControl = rate_control;
        return ce::video::BuildEncoderOptionPlan(config, ten_bit, "420", hdr);
    }

    // Every encoder with every rate control it has.
    template <typename Visit>
    void EachWorkingPair(const Visit& visit) const {
        for (const std::string& encoder : encoders_) {
            for (const std::string& rate_control : rate_controls_) {
                SCOPED_TRACE(::testing::Message() << encoder << ' ' << rate_control);
                if (Plan(encoder, rate_control, false, false).errors.empty())
                    visit(encoder, rate_control);
            }
        }
    }

    SettingsLayout layout_;
    std::vector<std::string> encoders_;
    std::vector<std::string> rate_controls_;
};

}  // namespace

TEST_F(EncoderLimitsTest, EachEncoderIsOfferedTheRateControlsItHas) {
    for (const std::string& encoder : encoders_) {
        const EncoderOptionPlan usual = Plan(encoder, "VBR", false, false);
        const LayoutRow* row = layout_.FindRow("Video.rate_control");
        const bool unread = std::any_of(row->encoder_limits.begin(), row->encoder_limits.end(),
                                        [&encoder](const EncoderLimit& limit) {
                                            return Names(limit, encoder) && limit.values.empty() && limit.advised.empty();
                                        });
        EXPECT_EQ(encoder.ends_with("_mf"), unread) << encoder;
        for (const std::string& rate_control : rate_controls_) {
            SCOPED_TRACE(::testing::Message() << encoder << ' ' << rate_control);
            const EncoderOptionPlan plan = Plan(encoder, rate_control, false, false);
            EXPECT_EQ(Limited("Video.rate_control", rate_control, encoder, rate_control), !plan.errors.empty());
            if (unread) {
                // It reads [MediaFoundation] rate_control instead, so this one changes nothing and has no row.
                EXPECT_EQ(usual.bitRate, plan.bitRate);
                EXPECT_EQ(usual.maxBitRate, plan.maxBitRate);
                EXPECT_EQ(usual.generatedOptions.size(), plan.generatedOptions.size());
            }
        }
    }
}

TEST_F(EncoderLimitsTest, TenBitIsOfferedWhereTheEncoderHasIt) {
    size_t refused = 0;
    EachWorkingPair([&](const std::string& encoder, const std::string& rate_control) {
        const bool fails = !Plan(encoder, rate_control, true, false).errors.empty();
        refused += fails ? 1 : 0;
        EXPECT_EQ(fails, Limited("Video.bit_depth", "10", encoder, rate_control));
        // Automatic asks the same question and falls back to 8-bit, so there is nothing to say about it.
        VideoConfig config = ce::video::option_test::MakeBaseVideoConfig(encoder);
        config.rateControl = rate_control;
        EXPECT_EQ(fails, !ce::video::TenBitRefusal(config).empty());
        EXPECT_FALSE(Limited("Video.bit_depth", "8", encoder, rate_control)) << "every encoder records 8-bit";
        EXPECT_FALSE(Limited("Video.bit_depth", "auto", encoder, rate_control));
        EXPECT_FALSE(Limited("Video.bit_depth", "auto", encoder, rate_control, true));
    });
    EXPECT_GT(refused, 0u);
}

TEST_F(EncoderLimitsTest, HdrIsOfferedWhereTheEncoderRecordsIt) {
    size_t refused = 0;
    EachWorkingPair([&](const std::string& encoder, const std::string& rate_control) {
        const bool fails = !Plan(encoder, rate_control, true, true).errors.empty();
        refused += fails ? 1 : 0;
        EXPECT_EQ(fails, Limited("Video.color_space", "bt2020", encoder, rate_control));
        EXPECT_EQ(fails, Limited("Video.color_space", "auto", encoder, rate_control, true));
        EXPECT_FALSE(Limited("Video.color_space", "bt709", encoder, rate_control)) << "every encoder records SDR";
        EXPECT_FALSE(Limited("Video.color_space", "auto", encoder, rate_control)) << "it works for SDR sources";
    });
    EXPECT_GT(refused, 0u);
}
