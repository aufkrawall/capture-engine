// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The names a layout document and the page have to agree on: the widgets the editor implements and the card sources
// that build their own body. They are read from both sides of the wire and need no parser, so they live in a unit of
// their own instead of in the document parser (webui_layout.cpp).
#include "frontend/webui/webui_layout.h"

#include <cstddef>

namespace ce::frontend::webui {
namespace {

// The widget names the layout document carries, indexed by LayoutWidget: one list for the enumeration, the
// parser and the page (assets/js/rows.js implements the same ones).
constexpr const char* kWidgetNames[] = {"segmented", "toggle", "select", "number", "slider", "choice", "text",
                                        "path",      "hotkey", "list",   "matrix", "ladder", "tracks"};
constexpr size_t kWidgetCount = sizeof(kWidgetNames) / sizeof(kWidgetNames[0]);
static_assert(kWidgetCount == 13, "the editor implements thirteen widgets");

// The card sources the page builds, in the order the error message lists them. The first group names no key: the
// shell's own three cards, the two preview panes - the Overlay page's canvas and the Face camera tab's frame - which
// paint a picture instead of rows, the Replay buffer tab's live size estimator, which computes a read-only summary
// from the current settings draft, and the Audio page's games, track overview and further devices
// (assets/js/audio_cards.js) and its connected devices with their levels (assets/js/audio_levels.js), whose sources
// are families and profiles rather than keys a layout can name. "platform_setup" is the tray menu's setup items
// (assets/js/platform_setup.js), which live in Windows and not in the settings file, and "sensor_times" how long the
// sensors take to answer (assets/js/sensor_times.js). The second
// group is a presentation of the rows the card names, so those cards do carry rows and the page lays them out its own
// way (assets/js/enhancements_views.js): a grid of presets and an ordered load list. The Unreal Engine 5 ladder needs
// no source of its own: it is the "ladder" widget, one row rendered as an ordered list of the levels the schema
// accepts.
constexpr const char* kShellPageSources[] = {"prefs",           "file",           "backup",
                                             "overlay_preview", "camera_preview", "replay_estimator",
                                             "settings_text",   "session_logs",   "redacted_summary",
                                             "audio_apps",      "audio_tracks",   "audio_devices",
                                             "audio_levels",    "platform_setup", "sensor_times"};
constexpr const char* kRowPageSources[] = {"dlss_matrix", "third_party_list"};
constexpr size_t kShellPageSourceCount = sizeof(kShellPageSources) / sizeof(kShellPageSources[0]);
constexpr size_t kRowPageSourceCount = sizeof(kRowPageSources) / sizeof(kRowPageSources[0]);

}  // namespace

const std::vector<std::string_view>& LayoutWidgetNames() {
    static const std::vector<std::string_view> names = [] {
        std::vector<std::string_view> collected;
        collected.reserve(kWidgetCount);
        for (const char* name : kWidgetNames)
            collected.emplace_back(name);
        return collected;
    }();
    return names;
}

const char* LayoutWidgetName(LayoutWidget widget) {
    const size_t index = static_cast<size_t>(widget);
    return index < kWidgetCount ? kWidgetNames[index] : nullptr;
}

bool IsLayoutEncoderName(std::string_view name) {
    const size_t split = name.find('_');
    const std::string_view codec = name.substr(0, split);
    const std::string_view family = split == std::string_view::npos ? name : name.substr(split + 1);
    const bool codec_known = codec == "h264" || codec == "hevc" || codec == "av1";
    const bool family_known = family == "nvenc" || family == "amf" || family == "qsv" || family == "mf";
    return split == std::string_view::npos ? codec_known || family_known : codec_known && family_known;
}

bool IsPageSource(std::string_view name) {
    for (size_t index = 0; index < kShellPageSourceCount; ++index) {
        if (name == kShellPageSources[index])
            return true;
    }
    for (size_t index = 0; index < kRowPageSourceCount; ++index) {
        if (name == kRowPageSources[index])
            return true;
    }
    return false;
}

bool PageSourceNamesRows(std::string_view name) {
    for (size_t index = 0; index < kRowPageSourceCount; ++index) {
        if (name == kRowPageSources[index])
            return true;
    }
    return false;
}

std::string PageSourceList() {
    std::string text;
    for (size_t index = 0; index < kShellPageSourceCount; ++index) {
        text += index == 0 ? "'" : ", '";
        text += kShellPageSources[index];
        text += '\'';
    }
    for (size_t index = 0; index < kRowPageSourceCount; ++index) {
        text += ", '";
        text += kRowPageSources[index];
        text += '\'';
    }
    return text;
}

bool ParseLayoutWidget(std::string_view name, LayoutWidget& out) {
    for (size_t index = 0; index < kWidgetCount; ++index) {
        if (name == kWidgetNames[index]) {
            out = static_cast<LayoutWidget>(index);
            return true;
        }
    }
    return false;
}

}  // namespace ce::frontend::webui
