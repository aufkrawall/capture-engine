#pragma once

// Shared by the tests of the encoder option plan.

#include <optional>
#include <string>
#include <vector>

#include "mediaengine/video/video_encoder_options.h"

namespace ce::video::option_test {

using ce::video::BuildEncoderOptionPlan;
using ce::video::EncoderOption;
using ce::video::EncoderOptionPlan;
using ce::video::NvencLookaheadActiveAfterOverrides;
using ce::video::OwnRateWork;
using ce::video::ParseBitrateString;

inline std::optional<std::string> FindOptionValue(const std::vector<EncoderOption>& options, const char* key) {
    for (const auto& option : options) {
        if (option.key == key) {
            return option.value;
        }
    }
    return std::nullopt;
}

inline bool HasMessageContaining(const std::vector<std::string>& messages, const std::string& needle) {
    for (const auto& message : messages) {
        if (message.find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
}

inline VideoConfig MakeBaseVideoConfig(const std::string& encoder) {
    VideoConfig config;
    config.encoder = encoder;
    config.rateControl = "VBR";
    config.bitrate = "75Mbps";
    config.maxBitrate = "150Mbps";
    config.profile = "auto";
    config.preset = "p3";
    config.tuning = "hq";
    config.multipass = "disabled";
    config.splitEncode = "0";
    config.qp = 23;
    config.lookahead = "off";
    config.spatialAq = false;
    config.temporalAq = false;
    config.aqStrength = 0;
    config.bFrames = 0;
    config.bRefMode = "disabled";
    return config;
}

}  // namespace ce::video::option_test
