// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The sensor read times: what the helper keeps of them, the mapping they are published in, and the document the runtime
// makes of it (common/ipc/sensor_read_times.h, runtime/core/sensor_read_times.cpp).
#include "common/ipc/sensor_read_times.h"

#include "frontend/webui/webui_json.h"
#include "runtime/core/core.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>

namespace {

using namespace ce::sensor_times;
using ce::frontend::webui::JsonLimits;
using ce::frontend::webui::JsonValue;

const Times& Of(const std::array<Times, kReadCount>& reads, Read read) {
    return reads[static_cast<size_t>(read)];
}

TEST(SensorReadTimes, TheTypicalTimeIsTheMedianAndOldReadsLeave) {
    Recorder recorder;
    for (const uint32_t us : {300u, 9000u, 200u, 310u, 290u})
        recorder.Add(Read::GpuFan, Source::Nvapi, 1u << 4, us);
    Times fan = Of(recorder.Current(), Read::GpuFan);
    EXPECT_EQ(fan.samples, 5u);
    EXPECT_EQ(fan.typicalUs, 300u) << "one slow read is not typical";
    EXPECT_EQ(fan.highestUs, 9000u);
    EXPECT_EQ(fan.lastUs, 290u);
    for (size_t index = 0; index < Recorder::kWindow; ++index)
        recorder.Add(Read::GpuFan, Source::Nvapi, 1u << 4, 100);
    fan = Of(recorder.Current(), Read::GpuFan);
    EXPECT_EQ(fan.samples, Recorder::kWindow);
    EXPECT_EQ(fan.highestUs, 100u);
    recorder.Clear();
    EXPECT_EQ(Of(recorder.Current(), Read::GpuFan).samples, 0u);
}

TEST(SensorReadTimes, ALookSeesThePublicationAndAsksForReadings) {
    // A number no process has, so that no running CaptureEngine is met.
    const uint32_t controller = 0xFFFFFFF1u;
    Snapshot seen;
    EXPECT_FALSE(Look(controller, 1000, seen)) << "no helper, nothing to see";

    Publisher publisher(controller);
    ASSERT_TRUE(publisher.Ready());
    EXPECT_FALSE(publisher.Wanted(0));
    ASSERT_TRUE(Look(controller, 1000, seen));
    EXPECT_EQ(seen.updatedMs, 0u);
    EXPECT_TRUE(publisher.Wanted(999));
    EXPECT_FALSE(publisher.Wanted(1000)) << "nobody has looked since";

    Recorder recorder;
    recorder.Add(Read::VramUsage, Source::Windows, 0, 4200);
    publisher.Publish(recorder, 1000, 77);
    ASSERT_TRUE(Look(controller, 2000, seen));
    EXPECT_EQ(seen.updatedMs, 77u);
    EXPECT_EQ(seen.pollIntervalMs, 1000u);
    EXPECT_EQ(Of(seen.reads, Read::VramUsage).typicalUs, 4200u);
}

TEST(SensorReadTimes, TheDocumentNamesWhatWasReadAndNothingElse) {
    EXPECT_EQ(ce::engine::SensorReadTimesJson(), "{\"available\":false}");

    Publisher publisher(GetCurrentProcessId());
    Recorder recorder;
    recorder.Add(Read::LibraryCpu, Source::Library, (1u << 0) | (1u << 2), 12400);
    recorder.Add(Read::GpuUsage, Source::Windows, 0, 50);
    publisher.Publish(recorder, 1000, GetTickCount64());

    const std::string text = ce::engine::SensorReadTimesJson();
    JsonValue document;
    ASSERT_TRUE(ParseJson(text, document, JsonLimits{}).ok()) << text;
    const JsonValue* reads = document.Member("reads");
    ASSERT_NE(reads, nullptr);
    ASSERT_EQ(reads->items.size(), 2u) << text;
    EXPECT_NE(text.find(R"({"name":"library_cpu","source":"library","values":["cpu_temperature","cpu_package_power"],)"
                        R"("last_us":12400,"typical_us":12400,"highest_us":12400,"samples":1})"),
              std::string::npos)
        << text;
    EXPECT_NE(text.find(R"({"name":"gpu_usage","source":"windows","values":[],)"), std::string::npos) << text;
    EXPECT_TRUE(publisher.Wanted(GetTickCount64())) << "reading the document asks for the next readings";
}

}  // namespace
