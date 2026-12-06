// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The image extent rule behind ce_overlay_render_preview and ce_camera_preview_frame: an image has no partial extent,
// because every field is both read and written.
#include "include/cengine/cengine.h"

#include "capi_telemetry_harness.h"

#include <gtest/gtest.h>

#include <cstddef>

using capi_telemetry_test::CapiTelemetryTest;

namespace {

// The extent that stops at width, and the one that stops just before needed: both leave a field the runtime has to
// read or write outside the caller's struct.
uint32_t ExtentOfWidthOnly() {
    return static_cast<uint32_t>(offsetof(ce_image_t, width) + sizeof(uint32_t));
}

uint32_t ExtentShortOfNeeded() {
    return static_cast<uint32_t>(offsetof(ce_image_t, needed));
}

}  // namespace

TEST_F(CapiTelemetryTest, ThePreviewRefusesAnImageExtentThatCannotDescribeOne) {
    ce_runtime_t* rt = CreateReady();
    ASSERT_NE(rt, nullptr);

    ce_image_t image{};
    // A short extent is refused rather than written past: the sizes would land outside the caller's struct, and a stale
    // `pixels` read from beyond it would become a memset of the reported size - up to the 64 MiB clamp.
    image.struct_size = ExtentOfWidthOnly();
    EXPECT_EQ(CE_E_INVALID_ARGUMENT,
              ce_overlay_render_preview(rt, nullptr, CE_OVERLAY_SAMPLE_NORMAL, 1920, 1080, &image));
    EXPECT_EQ(CE_E_INVALID_ARGUMENT, ce_camera_preview_frame(rt, "", &image));
    image.struct_size = ExtentShortOfNeeded();
    EXPECT_EQ(CE_E_INVALID_ARGUMENT,
              ce_overlay_render_preview(rt, nullptr, CE_OVERLAY_SAMPLE_NORMAL, 1920, 1080, &image));

    // The whole struct is admitted, and what happens next is the renderer's business rather than the extent's.
    image.struct_size = static_cast<uint32_t>(sizeof(ce_image_t));
    EXPECT_NE(CE_E_INVALID_ARGUMENT,
              ce_overlay_render_preview(rt, nullptr, CE_OVERLAY_SAMPLE_NORMAL, 1920, 1080, &image));

    // A NULL pixels with a non-zero capacity is still the caller's mistake, not a request for the size.
    image.capacity = 4096;
    EXPECT_EQ(CE_E_INVALID_ARGUMENT,
              ce_overlay_render_preview(rt, nullptr, CE_OVERLAY_SAMPLE_NORMAL, 1920, 1080, &image));
}
