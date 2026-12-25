#include <gtest/gtest.h>

#include <string>

#include "video_encoder_options_test_support.h"

// Which parts of NVENC's rate control CE takes over, and what NVENC is told then.

using namespace ce::video::option_test;

TEST(VideoEncoderOwnRateWorkTest, OwnRateWorkReplacesNvencsPartByPart) {
    VideoConfig config = MakeBaseVideoConfig("av1_nvenc");
    EXPECT_FALSE(ce::video::WantedOwnRateWork(config).Any()) << "off is off";
    config.spatialAq = true;
    config.temporalAq = true;
    config.aqStrength = 11;
    config.multipass = "qres";
    const ce::video::OwnRateWork wanted = ce::video::WantedOwnRateWork(config);
    EXPECT_TRUE(wanted.spatialAq && wanted.temporalAq && wanted.firstPass);
    const EncoderOptionPlan plan = BuildEncoderOptionPlan(config, true, "420", false, wanted);
    EXPECT_TRUE(plan.errors.empty());
    EXPECT_EQ(FindOptionValue(plan.generatedOptions, "qp_delta_map").value_or(""), "1");
    EXPECT_EQ(FindOptionValue(plan.generatedOptions, "spatial-aq").value_or(""), "0");
    EXPECT_EQ(FindOptionValue(plan.generatedOptions, "temporal-aq").value_or(""), "0");
    EXPECT_EQ(FindOptionValue(plan.generatedOptions, "multipass").value_or(""), "disabled");
    EXPECT_FALSE(FindOptionValue(plan.generatedOptions, "aq-strength").has_value());
    EXPECT_FALSE(HasMessageContaining(plan.warnings, "aq_strength"));
    // What CE cannot do here, NVENC does as before: all of it, or only the first pass.
    const EncoderOptionPlan fallback = BuildEncoderOptionPlan(config, true, "420", false, {});
    EXPECT_FALSE(FindOptionValue(fallback.generatedOptions, "qp_delta_map").has_value());
    EXPECT_EQ(FindOptionValue(fallback.generatedOptions, "spatial-aq").value_or(""), "1");
    EXPECT_EQ(FindOptionValue(fallback.generatedOptions, "temporal-aq").value_or(""), "1");
    EXPECT_EQ(FindOptionValue(fallback.generatedOptions, "multipass").value_or(""), "qres");
    ce::video::OwnRateWork withoutPass = wanted;
    withoutPass.firstPass = false;
    const EncoderOptionPlan partly = BuildEncoderOptionPlan(config, true, "420", false, withoutPass);
    EXPECT_EQ(FindOptionValue(partly.generatedOptions, "multipass").value_or(""), "qres");
    EXPECT_EQ(FindOptionValue(partly.generatedOptions, "temporal-aq").value_or(""), "0");
    // Every codec, no other encoder.
    for (const char* encoder : {"hevc_nvenc", "h264_nvenc"}) {
        config.encoder = encoder;
        const ce::video::OwnRateWork own = ce::video::WantedOwnRateWork(config);
        EXPECT_TRUE(own.spatialAq && own.temporalAq && own.firstPass) << encoder;
    }
    config.encoder = "av1_amf";
    EXPECT_FALSE(ce::video::WantedOwnRateWork(config).Any());
}

TEST(VideoEncoderOwnRateWorkTest, CustomOptionsAskForNvencsOwnRateWork) {
    VideoConfig config = MakeBaseVideoConfig("av1_nvenc");
    config.spatialAq = true;
    config.temporalAq = true;
    config.multipass = "qres";
    const auto wanted = [&](const char* customOptions) {
        config.customOptions = customOptions;
        const ce::video::OwnRateWork own = ce::video::WantedOwnRateWork(config);
        return std::string(own.spatialAq ? "s" : "-") + (own.temporalAq ? "t" : "-") + (own.firstPass ? "p" : "-");
    };
    EXPECT_EQ(wanted("zerolatency=1"), "stp");
    EXPECT_EQ(wanted("spatial-aq=1"), "-tp");
    EXPECT_EQ(wanted("Spatial_AQ=0"), "-tp");
    EXPECT_EQ(wanted("aq-strength=15"), "-tp") << "a strength for NVENC's own";
    EXPECT_EQ(wanted("temporal-aq=1"), "s-p");
    EXPECT_EQ(wanted("multipass=qres"), "st-");
    EXPECT_EQ(wanted("cq=24"), "st-");
    // A QP map raises lossless's QP of 0. Measured: HEVC files came out 13 % smaller, H.264 ones 19 %.
    config.lookahead = "auto";
    EXPECT_EQ(wanted("tune=lossless"), "---");
    config.customOptions.clear();
    config.tuning = "Lossless";
    EXPECT_FALSE(ce::video::WantedOwnRateWork(config).Any());
    const EncoderOptionPlan plan = BuildEncoderOptionPlan(config, false, "420", false, {});
    EXPECT_EQ(FindOptionValue(plan.generatedOptions, "spatial-aq").value_or(""), "0") << "NVENC does not open with it";
    EXPECT_EQ(FindOptionValue(plan.generatedOptions, "temporal-aq").value_or(""), "0");
    EXPECT_TRUE(HasMessageContaining(plan.warnings, "left out with lossless"));
}

TEST(VideoEncoderOwnRateWorkTest, OwnLookaheadReplacesNvencsAtEveryRateControl) {
    VideoConfig config = MakeBaseVideoConfig("hevc_nvenc");
    const auto depth = [&](const char* lookahead, const char* rateControl = "vbr", const char* customOptions = "") {
        config.lookahead = lookahead;
        config.rateControl = rateControl;
        config.customOptions = customOptions;
        return ce::video::WantedOwnRateWork(config).lookahead;
    };
    EXPECT_EQ(depth("off"), 0);
    EXPECT_EQ(depth("0"), 0);
    EXPECT_EQ(depth("auto"), ce::video::kOwnLookaheadFrames);
    EXPECT_EQ(depth("31"), ce::video::kOwnLookaheadFrames);
    EXPECT_EQ(depth("2"), 2);
    EXPECT_EQ(depth("nonsense"), 0) << "reported by the option plan";
    EXPECT_EQ(depth("auto", "cq"), ce::video::kOwnLookaheadFrames);
    EXPECT_EQ(depth("auto", "vbr", "rc-lookahead=8"), 0);

    config.customOptions.clear();
    config.lookahead = "20";
    const ce::video::OwnRateWork wanted = ce::video::WantedOwnRateWork(config);
    EXPECT_TRUE(wanted.Any());
    const EncoderOptionPlan own = BuildEncoderOptionPlan(config, false, "420", false, wanted);
    EXPECT_EQ(FindOptionValue(own.generatedOptions, "rc-lookahead").value_or(""), "0");
    EXPECT_EQ(FindOptionValue(own.generatedOptions, "qp_delta_map").value_or(""), "1");
    // Without CE's NVENC looks ahead as before.
    const EncoderOptionPlan nvencs = BuildEncoderOptionPlan(config, false, "420", false, {});
    EXPECT_EQ(FindOptionValue(nvencs.generatedOptions, "rc-lookahead").value_or(""), "20");
}

TEST(VideoEncoderOwnRateWorkTest, ASmallFirstPassNeedsABitrateToDistribute) {
    VideoConfig config = MakeBaseVideoConfig("av1_nvenc");
    config.multipass = "qres";
    for (const char* rateControl : {"", "vbr", "cbr"}) {
        config.rateControl = rateControl;
        EXPECT_TRUE(ce::video::WantedOwnRateWork(config).firstPass) << rateControl;
    }
    config.rateControl = "cq";
    config.qp = 28;
    EXPECT_FALSE(ce::video::WantedOwnRateWork(config).firstPass);
    const EncoderOptionPlan quality = BuildEncoderOptionPlan(config, true, "420", false);
    EXPECT_EQ(FindOptionValue(quality.generatedOptions, "multipass").value_or(""), "disabled");
    EXPECT_TRUE(HasMessageContaining(quality.warnings, "multipass=qres is left out"));
    // A full-resolution pass never needs the 3D engine and stays NVENC's.
    config.multipass = "fullres";
    EXPECT_EQ(FindOptionValue(BuildEncoderOptionPlan(config, true, "420", false).generatedOptions, "multipass").value_or(""),
              "fullres");
    config.rateControl = "vbr";
    EXPECT_FALSE(ce::video::WantedOwnRateWork(config).firstPass);
}
