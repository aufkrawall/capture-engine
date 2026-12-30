// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The document of ce_sensors_read_times (runtime/core/core.h).
#include "runtime/core/core.h"

#include "common/config/config_json.h"
#include "common/ipc/sensor_read_times.h"

#include <windows.h>

#include <string>
#include <string_view>

namespace ce::engine {
namespace {

// Long enough that a page asking every second or two never lets the helper stop in between.
constexpr uint64_t kWantedMs = 5000;

void AppendNumber(std::string& out, std::string_view key, uint64_t value) {
    out += ",\"";
    out += key;
    out += "\":" + std::to_string(value);
}

}  // namespace

std::string SensorReadTimesJson() {
    const uint64_t now = GetTickCount64();
    ce::sensor_times::Snapshot snapshot;
    if (!ce::sensor_times::Look(GetCurrentProcessId(), now + kWantedMs, snapshot))
        return "{\"available\":false}";
    std::string out = "{\"available\":true";
    AppendNumber(out, "poll_interval_ms", snapshot.pollIntervalMs);
    if (snapshot.updatedMs != 0)
        AppendNumber(out, "age_ms", now > snapshot.updatedMs ? now - snapshot.updatedMs : 0);
    out += ",\"reads\":[";
    bool first = true;
    for (size_t index = 0; index < ce::sensor_times::kReadCount; ++index) {
        const ce::sensor_times::Times& times = snapshot.reads[index];
        if (times.samples == 0 || times.source >= static_cast<uint32_t>(ce::sensor_times::Source::Count))
            continue;
        out += first ? "{\"name\":" : ",{\"name\":";
        first = false;
        ce::config::AppendJsonString(out, ce::sensor_times::kReadNames[index]);
        out += ",\"source\":";
        ce::config::AppendJsonString(out, ce::sensor_times::kSourceNames[times.source]);
        out += ",\"values\":[";
        bool firstValue = true;
        for (size_t metric = 0; metric < ce::sensor_times::kMetricReads; ++metric) {
            if (!(times.metrics & (1u << metric)))
                continue;
            if (!firstValue)
                out += ',';
            firstValue = false;
            ce::config::AppendJsonString(out, ce::sensor_times::kReadNames[metric]);
        }
        out += ']';
        AppendNumber(out, "last_us", times.lastUs);
        AppendNumber(out, "typical_us", times.typicalUs);
        AppendNumber(out, "highest_us", times.highestUs);
        AppendNumber(out, "samples", times.samples);
        out += '}';
    }
    return out + "]}";
}

}  // namespace ce::engine
