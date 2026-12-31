// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The words a [HardwareSensors] value may name as its source, and which of them can read it at all. Beside these a value
// is "auto" (the best source this PC has), "off" or an exact LibreHardwareMonitor identifier. The config loader, the
// source plan of the sensors helper and the settings page's lists all follow this one table.

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace ce::hardware_sensors {

enum class SourceChoice : uint8_t { None, Nvml, Nvapi, Windows, Library };

struct SourceWord {
    std::string_view word;
    SourceChoice source;
};
inline constexpr std::array<SourceWord, 4> kSourceWords{{
    {"nvml", SourceChoice::Nvml},
    {"nvapi", SourceChoice::Nvapi},
    {"windows", SourceChoice::Windows},
    {"lhm", SourceChoice::Library},
}};

// The source a selector names; None for auto, off, an identifier and anything unknown.
constexpr SourceChoice ChosenSource(std::string_view selector) {
    for (const SourceWord& entry : kSourceWords) {
        if (entry.word == selector)
            return entry.source;
    }
    return SourceChoice::None;
}

struct MetricSources {
    std::string_view key;
    // The first one is what auto prefers where the PC has it. LibreHardwareMonitor reads every value.
    std::array<SourceChoice, 2> native;
};
inline constexpr std::array<MetricSources, 11> kMetricSources{{
    {"cpu_temperature", {}},
    {"gpu_temperature", {SourceChoice::Nvml}},
    {"cpu_package_power", {}},
    {"gpu_package_power", {SourceChoice::Nvml, SourceChoice::Nvapi}},
    {"gpu_fan", {SourceChoice::Nvapi}},
    {"cpu_core_clock", {SourceChoice::Windows}},
    {"gpu_core_clock", {SourceChoice::Nvml}},
    {"gpu_memory_clock", {SourceChoice::Nvml}},
    {"gpu_voltage", {SourceChoice::Nvapi}},
    {"gpu_hotspot_temperature", {SourceChoice::Nvapi}},
    {"gpu_memory_temperature", {SourceChoice::Nvapi}},
}};

// Whether `source` can read the value `key` on a PC that has it.
constexpr bool SourceReads(std::string_view key, SourceChoice source) {
    if (source == SourceChoice::None)
        return false;
    for (const MetricSources& metric : kMetricSources) {
        if (metric.key == key)
            return source == SourceChoice::Library || metric.native[0] == source || metric.native[1] == source;
    }
    return false;
}

}  // namespace ce::hardware_sensors
