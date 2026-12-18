// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The sound devices of the browser fixture's machine: a default output, two TVs of one name, and one microphone. A
// headset can be plugged in, the second TV can play, and the microphone has a level while it is tested.

#include "frontend/webui/webui_runtime_facade.h"

#include <mutex>
#include <string>
#include <string_view>

namespace ce::test_webui_audio {

using namespace ce::frontend::webui;

inline constexpr const char* kSpeakers = "{0.0.0.00000000}.{00000001-aaaa-bbbb-cccc-000000000000}";
inline constexpr const char* kTelevision = "{0.0.0.00000000}.{00000002-aaaa-bbbb-cccc-000000000000}";
inline constexpr const char* kSecondTelevision = "{0.0.0.00000000}.{00000003-aaaa-bbbb-cccc-000000000000}";
inline constexpr const char* kHeadset = "{0.0.0.00000000}.{00000005-aaaa-bbbb-cccc-000000000000}";
inline constexpr const char* kMicrophone = "{0.0.1.00000000}.{00000004-aaaa-bbbb-cccc-000000000000}";

class Machine {
public:
    DeviceInventory Devices() {
        const std::lock_guard<std::mutex> lock(mutex_);
        DeviceInventory inventory;
        inventory.audio = {{kSpeakers, "Speakers (Card)", false, true},
                           {kTelevision, "TV (HDMI)", false, false},
                           {kSecondTelevision, "TV (HDMI)", false, false},
                           {kMicrophone, "Microphone (USB Mic)", true, true}};
        if (headset_)
            inventory.audio.push_back({kHeadset, "Headset (BT)", false, false});
        return inventory;
    }
    AudioLevels Levels() {
        const std::lock_guard<std::mutex> lock(mutex_);
        AudioLevels levels;
        levels.available = true;
        levels.endpoints = {{kSpeakers, false, true, false, 40u},
                            {kTelevision, false, false, false, 0u},
                            {kSecondTelevision, false, false, false, television_ ? 55u : 0u},
                            {kMicrophone, true, true, true, testing_ ? std::optional<uint32_t>(70u) : std::nullopt}};
        if (headset_)
            levels.endpoints.push_back({kHeadset, false, false, true, 0u});
        return levels;
    }
    ListenOutcome Listen(std::string_view id) {
        const std::lock_guard<std::mutex> lock(mutex_);
        testing_ = id == kMicrophone;
        return testing_ ? ListenOutcome::Listening : id.empty() ? ListenOutcome::Stopped : ListenOutcome::UnknownDevice;
    }
    // "headset on|off" plugs it in or out, "tv on|off" lets the second TV play; answers whether the microphone is open.
    std::string Script(const std::string& what, const std::string& state) {
        const std::lock_guard<std::mutex> lock(mutex_);
        (what == "headset" ? headset_ : television_) = state == "on";
        return testing_ ? "listening" : "closed";
    }

private:
    std::mutex mutex_;
    bool headset_ = false;
    bool television_ = false;
    bool testing_ = false;
};

}  // namespace ce::test_webui_audio
