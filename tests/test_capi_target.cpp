// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The API 2.3 target entry points: ce_runtime_get_target and ce_runtime_get_recent_targets, called exactly as a client
// calls them. The target is injected through the telemetry seam (capi_telemetry_harness.h), so the tests pin the
// extent rule, the "nothing hooked" answer, the UTF-8 cut of the names and the bounded recent-target ring.
#include "capi_telemetry_harness.h"

#include "include/cengine/cengine.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace {

using capi_telemetry_test::CapiTelemetryTest;
using capi_telemetry_test::MakeTarget;
using ce::engine::TelemetrySample;
using ce::engine::TargetSnapshot;

constexpr unsigned char kCanary = 0xAB;

bool Untouched(const ce_target_info_t& info, uint32_t from) {
    const auto* bytes = reinterpret_cast<const unsigned char*>(&info);
    for (uint32_t i = from; i < sizeof(ce_target_info_t); ++i)
        if (bytes[i] != kCanary)
            return false;
    return true;
}

TelemetrySample SampleWithTarget(const TargetSnapshot& target) {
    TelemetrySample sample;
    sample.target = target;
    return sample;
}

std::string FieldText(const char (&field)[256]) {
    return std::string(field);
}

// The recent targets a client reads with a full-extent item array.
std::vector<ce_target_info_t> ReadRecent(ce_runtime_t* rt, uint32_t capacity, uint32_t* total) {
    std::vector<ce_target_info_t> items(capacity ? capacity : 1);
    std::memset(items.data(), 0, sizeof(ce_target_info_t) * items.size());
    EXPECT_EQ(ce_runtime_get_recent_targets(rt, capacity ? items.data() : nullptr, sizeof(ce_target_info_t),
                                            capacity, total),
              CE_OK);
    items.resize(capacity);
    return items;
}

ce_target_info_t ReadTarget(ce_runtime_t* rt, ce_status_t* status) {
    ce_target_info_t info{};
    info.struct_size = sizeof(info);
    *status = ce_runtime_get_target(rt, &info);
    return info;
}

}  // namespace

TEST_F(CapiTelemetryTest, TheHookedTargetIsReportedFieldByField) {
    ce_runtime_t* rt = CreateReady();
    ASSERT_NE(rt, nullptr);
    TargetSnapshot target = MakeTarget(4242, "game.exe", "Talos");
    target.graphicsApi = CE_GRAPHICS_API_NONE;  // nothing publishes the hooked API yet
    target.fgKind = CE_FG_DLSS;
    target.fgFactor = 3;
    target.fpsMilli = 119'940;
    target.injected = true;  // a published target is one the hook is inside of (include/cengine/cengine.h)
    target.overlayVisible = true;
    SetSample(SampleWithTarget(target));

    ce_status_t status = CE_E_INTERNAL;
    const ce_target_info_t info = ReadTarget(rt, &status);
    ASSERT_EQ(status, CE_OK);
    EXPECT_EQ(info.pid, 4242u);
    EXPECT_EQ(FieldText(info.process_name), "game.exe");
    EXPECT_EQ(FieldText(info.profile_name), "Talos");
    EXPECT_EQ(info.graphics_api, CE_GRAPHICS_API_NONE);
    EXPECT_EQ(info.fg_kind, CE_FG_DLSS);
    EXPECT_EQ(info.fg_factor, 3u);
    EXPECT_EQ(info.fps_milli, 119'940u);
    // CE_TARGET_INFO.injected is "the hook is inside the process", which is what a hooked target is: 1, never the
    // "not measured" 0.
    EXPECT_EQ(info.injected, 1u);
    EXPECT_EQ(info.overlay_visible, 1u);
    EXPECT_EQ(info.benchmark_active, 0u);
    EXPECT_EQ(info.struct_size, sizeof(ce_target_info_t));  // the caller's extent is never written
}

TEST_F(CapiTelemetryTest, NothingHookedIsNotFoundAndLeavesTheStructUntouched) {
    ce_runtime_t* rt = CreateReady();
    ASSERT_NE(rt, nullptr);

    ce_target_info_t info;
    std::memset(&info, kCanary, sizeof(info));
    info.struct_size = sizeof(info);
    EXPECT_EQ(ce_runtime_get_target(rt, &info), CE_E_NOT_FOUND);
    EXPECT_TRUE(Untouched(info, sizeof(uint32_t)));

    // A game that disconnected is "nothing hooked" again, and its history stays readable.
    SetSample(SampleWithTarget(MakeTarget(9001, "left.exe")));
    ce_status_t status = CE_E_INTERNAL;
    ASSERT_EQ(ReadTarget(rt, &status).pid, 9001u);
    ASSERT_EQ(status, CE_OK);
    SetSample(TelemetrySample{});
    EXPECT_EQ(ce_runtime_get_target(rt, &info), CE_E_NOT_FOUND);
    uint32_t total = 0;
    const std::vector<ce_target_info_t> recent = ReadRecent(rt, 4, &total);
    ASSERT_EQ(total, 1u);
    EXPECT_EQ(recent[0].pid, 9001u);
}

TEST_F(CapiTelemetryTest, TheTargetExtentCoversEachFieldOnItsOwn) {
    ce_runtime_t* rt = CreateReady();
    ASSERT_NE(rt, nullptr);
    TargetSnapshot target = MakeTarget(77, "extent.exe", "Extent");
    target.overlayVisible = true;
    SetSample(SampleWithTarget(target));

    // A client whose struct ends after pid receives the pid and nothing else.
    ce_target_info_t info;
    std::memset(&info, kCanary, sizeof(info));
    info.struct_size = static_cast<uint32_t>(offsetof(ce_target_info_t, process_name));
    ASSERT_EQ(ce_runtime_get_target(rt, &info), CE_OK);
    EXPECT_EQ(info.pid, 77u);
    EXPECT_TRUE(Untouched(info, static_cast<uint32_t>(offsetof(ce_target_info_t, process_name))));

    // An extent that covers the two names and stops before the counters.
    std::memset(&info, kCanary, sizeof(info));
    info.struct_size = static_cast<uint32_t>(offsetof(ce_target_info_t, graphics_api));
    ASSERT_EQ(ce_runtime_get_target(rt, &info), CE_OK);
    EXPECT_EQ(info.pid, 77u);
    EXPECT_EQ(FieldText(info.process_name), "extent.exe");
    EXPECT_EQ(FieldText(info.profile_name), "Extent");
    EXPECT_TRUE(Untouched(info, static_cast<uint32_t>(offsetof(ce_target_info_t, graphics_api))));
}

TEST_F(CapiTelemetryTest, ATargetExtentWithoutAPidIsRefused) {
    ce_runtime_t* rt = CreateReady();
    ASSERT_NE(rt, nullptr);
    ce_target_info_t info;
    std::memset(&info, kCanary, sizeof(info));
    info.struct_size = static_cast<uint32_t>(offsetof(ce_target_info_t, pid));
    EXPECT_EQ(ce_runtime_get_target(rt, &info), CE_E_INVALID_ARGUMENT);
    EXPECT_TRUE(Untouched(info, sizeof(uint32_t)));
}

TEST_F(CapiTelemetryTest, ANameIsCutAtAUtf8CharacterBoundary) {
    ce_runtime_t* rt = CreateReady();
    ASSERT_NE(rt, nullptr);
    // 254 ASCII bytes, then a two-byte character whose first byte lands at index 254 and whose continuation byte would
    // be the 256th byte: the cut must drop the whole character instead of splitting it.
    const std::string longName = std::string(254, 'a') + "\xC3\xA9" + "tail";
    SetSample(SampleWithTarget(MakeTarget(5, longName)));

    ce_status_t status = CE_E_INTERNAL;
    const ce_target_info_t info = ReadTarget(rt, &status);
    ASSERT_EQ(status, CE_OK);
    EXPECT_EQ(std::strlen(info.process_name), 254u);
    EXPECT_EQ(FieldText(info.process_name), std::string(254, 'a'));
    // A name that fits is returned whole.
    SetSample(SampleWithTarget(MakeTarget(6, "fits.exe")));
    EXPECT_EQ(FieldText(ReadTarget(rt, &status).process_name), "fits.exe");
}

TEST_F(CapiTelemetryTest, RecentTargetsAreNewestFirstWithoutRepeats) {
    ce_runtime_t* rt = CreateReady();
    ASSERT_NE(rt, nullptr);
    uint32_t total = 0;
    ASSERT_EQ(ce_runtime_get_recent_targets(rt, nullptr, sizeof(ce_target_info_t), 0, &total), CE_OK);
    EXPECT_EQ(total, 0u);  // nothing hooked yet

    SetSample(SampleWithTarget(MakeTarget(11, "first.exe")));
    SetSample(SampleWithTarget(MakeTarget(22, "second.exe")));
    std::vector<ce_target_info_t> recent = ReadRecent(rt, 4, &total);
    ASSERT_EQ(total, 2u);
    EXPECT_EQ(recent[0].pid, 22u);  // newest first
    EXPECT_EQ(recent[1].pid, 11u);

    // The first game comes back: it moves to the front instead of appearing twice.
    SetSample(SampleWithTarget(MakeTarget(11, "first.exe")));
    recent = ReadRecent(rt, 4, &total);
    ASSERT_EQ(total, 2u);
    EXPECT_EQ(recent[0].pid, 11u);
    EXPECT_EQ(recent[1].pid, 22u);
    EXPECT_EQ(FieldText(recent[0].process_name), "first.exe");
}

TEST_F(CapiTelemetryTest, RecentTargetsReportTheTotalAndCutTheCopyAtCapacity) {
    ce_runtime_t* rt = CreateReady();
    ASSERT_NE(rt, nullptr);
    SetSample(SampleWithTarget(MakeTarget(11, "first.exe")));
    SetSample(SampleWithTarget(MakeTarget(22, "second.exe")));
    SetSample(SampleWithTarget(MakeTarget(33, "third.exe")));

    uint32_t total = 0;
    const std::vector<ce_target_info_t> one = ReadRecent(rt, 1, &total);
    ASSERT_EQ(total, 3u);  // the ring's size, like ce_enumerate_monitors' count
    ASSERT_EQ(one.size(), 1u);
    EXPECT_EQ(one[0].pid, 33u);

    // A count query without an array answers the same total.
    total = 0;
    ASSERT_EQ(ce_runtime_get_recent_targets(rt, nullptr, sizeof(ce_target_info_t), 0, &total), CE_OK);
    EXPECT_EQ(total, 3u);
}

TEST_F(CapiTelemetryTest, TheRecentRingKeepsTheNewestThirtyTwo) {
    ce_runtime_t* rt = CreateReady();
    ASSERT_NE(rt, nullptr);
    for (uint32_t pid = 1; pid <= 33; ++pid)
        SetSample(SampleWithTarget(MakeTarget(pid, "game" + std::to_string(pid) + ".exe")));

    uint32_t total = 0;
    const std::vector<ce_target_info_t> recent = ReadRecent(rt, 40, &total);
    ASSERT_EQ(total, 32u);  // 33 games were hooked; the ring keeps the newest 32
    ASSERT_EQ(recent.size(), 40u);
    EXPECT_EQ(recent[0].pid, 33u);   // newest
    EXPECT_EQ(recent[31].pid, 2u);   // the first one was dropped
    EXPECT_EQ(recent[32].pid, 0u);   // and nothing beyond the ring was written
}

TEST_F(CapiTelemetryTest, AnItemSizeBelowTheTargetStructIsRefused) {
    ce_runtime_t* rt = CreateReady();
    ASSERT_NE(rt, nullptr);
    uint32_t total = 0;
    ce_target_info_t item{};
    EXPECT_EQ(ce_runtime_get_recent_targets(rt, &item, sizeof(ce_target_info_t) - 1, 1, &total),
              CE_E_INVALID_ARGUMENT);
    EXPECT_EQ(ce_runtime_get_recent_targets(rt, &item, sizeof(ce_target_info_t), 1, nullptr), CE_E_INVALID_ARGUMENT);
    EXPECT_EQ(ce_runtime_get_recent_targets(rt, nullptr, sizeof(ce_target_info_t), 1, &total),
              CE_E_INVALID_ARGUMENT);
}

TEST_F(CapiTelemetryTest, ALargerItemSizeFillsOnlyTheExtentThisBuildKnows) {
    ce_runtime_t* rt = CreateReady();
    ASSERT_NE(rt, nullptr);
    SetSample(SampleWithTarget(MakeTarget(64, "wide.exe")));

    // A later client's longer struct: the stride is larger, and every byte past this build's struct stays as the
    // caller initialized it.
    struct WiderTarget {
        ce_target_info_t known;
        unsigned char padding[16];
    };
    WiderTarget wider;
    std::memset(&wider, kCanary, sizeof(wider));
    wider.known.struct_size = static_cast<uint32_t>(sizeof(wider));
    uint32_t total = 0;
    ASSERT_EQ(ce_runtime_get_recent_targets(rt, &wider.known, static_cast<uint32_t>(sizeof(wider)), 1, &total), CE_OK);
    EXPECT_EQ(total, 1u);
    EXPECT_EQ(wider.known.pid, 64u);
    EXPECT_EQ(FieldText(wider.known.process_name), "wide.exe");
    for (unsigned char byte : wider.padding)
        EXPECT_EQ(byte, kCanary);
}

TEST_F(CapiTelemetryTest, ALargerItemSizeStridesPastEachRecordAndKeepsItsPadding) {
    ce_runtime_t* rt = CreateReady();
    ASSERT_NE(rt, nullptr);
    SetSample(SampleWithTarget(MakeTarget(11, "first.exe", "One")));
    SetSample(SampleWithTarget(MakeTarget(22, "second.exe", "Two")));

    // A later client's array: this build's struct plus a 16-byte tail, so the second record starts 564 bytes after the
    // first. A stride of sizeof(ce_target_info_t) would have written record 1 at byte 548 and overwritten record 0's
    // tail with record 1's fields.
    struct WiderTarget {
        ce_target_info_t known;
        unsigned char padding[16];
    };
    static_assert(alignof(WiderTarget) == alignof(ce_target_info_t), "the wider struct must keep the item alignment");
    static_assert(sizeof(WiderTarget) == sizeof(ce_target_info_t) + 16, "the wider struct must keep the item width");
    WiderTarget wider[2];
    std::memset(wider, kCanary, sizeof(wider));
    for (WiderTarget& item : wider)
        item.known.struct_size = static_cast<uint32_t>(sizeof(WiderTarget));

    uint32_t total = 0;
    ASSERT_EQ(ce_runtime_get_recent_targets(rt, &wider[0].known, static_cast<uint32_t>(sizeof(WiderTarget)), 2, &total),
              CE_OK);
    ASSERT_EQ(total, 2u);
    // Each record carries its own values, newest first.
    EXPECT_EQ(wider[0].known.pid, 22u);
    EXPECT_EQ(FieldText(wider[0].known.process_name), "second.exe");
    EXPECT_EQ(FieldText(wider[0].known.profile_name), "Two");
    EXPECT_EQ(wider[1].known.pid, 11u);
    EXPECT_EQ(FieldText(wider[1].known.process_name), "first.exe");
    EXPECT_EQ(FieldText(wider[1].known.profile_name), "One");
    EXPECT_EQ(wider[0].known.struct_size, static_cast<uint32_t>(sizeof(WiderTarget)));  // never written
    EXPECT_EQ(wider[1].known.struct_size, static_cast<uint32_t>(sizeof(WiderTarget)));
    // The tail neither record owns is untouched, and record 1 never reaches into record 0.
    for (unsigned char byte : wider[0].padding)
        EXPECT_EQ(byte, kCanary);
    for (unsigned char byte : wider[1].padding)
        EXPECT_EQ(byte, kCanary);
}
