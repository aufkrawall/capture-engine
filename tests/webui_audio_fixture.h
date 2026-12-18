// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The sound devices of the browser fixture's machine: a default output, two TVs of one name, and one microphone.

#include "frontend/webui/webui_runtime_facade.h"

namespace ce::test_webui_audio {

inline ce::frontend::webui::DeviceInventory Devices() {
    ce::frontend::webui::DeviceInventory inventory;
    inventory.audio = {
        {"{0.0.0.00000000}.{00000001-aaaa-bbbb-cccc-000000000000}", "Speakers (Card)", false, true},
        {"{0.0.0.00000000}.{00000002-aaaa-bbbb-cccc-000000000000}", "TV (HDMI)", false, false},
        {"{0.0.0.00000000}.{00000003-aaaa-bbbb-cccc-000000000000}", "TV (HDMI)", false, false},
        {"{0.0.1.00000000}.{00000004-aaaa-bbbb-cccc-000000000000}", "Microphone (USB Mic)", true, true},
    };
    return inventory;
}

}  // namespace ce::test_webui_audio
