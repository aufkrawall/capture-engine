// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The settings preview's pixels and the buffer contract behind ce_overlay_render_preview (API 2.3).
//
// What the hashes pin: every render builds its own font atlas, renderer and canvas, so the same settings must come
// out byte-identical twice in one run. A fixed digest would pin this machine's fonts, which is why the test compares
// two renders and the samples against each other instead.
//
// What the composite test pins: the preview's image is the overlay's DirectDraw composite of the same draw list. The
// test takes the panel, style, placement and graph the renderer builds, paints them through the hook's route
// (CustomOverlay::Renderer behind the headless backend, then overlay_cpu_raster::UpdateCommandCache, then its own
// straight-alpha conversion) and compares the bytes. It does not cover the hook's telemetry-to-row mapping, which
// needs a game and lives in hook/overlay/overlay_adapter_render.cpp.

#include "include/cengine/cengine.h"

#include "common/config/config.h"
#include "common/config/config_ini_reader.h"
#include "common/overlay/custom_overlay_cpu_raster_backend.h"
#include "common/overlay/overlay_cpu_raster.h"
#include "common/overlay/overlay_panel_draw.h"
#include "runtime/api/settings_edit.h"
#include "runtime/core/overlay_preview.h"
#include "runtime/core/overlay_preview_paint.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

namespace {

using ce::engine::OverlayPreviewSample;
using ce::runtime::SettingsEdit;

// A preview canvas a page would ask for: small enough that the test's two composites stay cheap.
constexpr uint32_t kCanvasWidth = 640;
constexpr uint32_t kCanvasHeight = 360;

const OverlayPreviewSample kSamples[] = {OverlayPreviewSample::Normal, OverlayPreviewSample::FrameGeneration,
                                         OverlayPreviewSample::EncoderOverload, OverlayPreviewSample::Idle};

// Every sensor on its default, auto.
const HardwareSensorsConfig& DefaultSensors() {
    static const HardwareSensorsConfig sensors;
    return sensors;
}

// The [Overlay] settings the loader resolves from `overlayIni`, so the test never states a default the loader owns.
OverlayConfig LoaderOverlay(const std::string& overlayIni) {
    AppConfig config;
    LoadConfigFromDocument(ce::config_text::ParseUtf8Ini("[Overlay]\n" + overlayIni), config, "");
    return config.overlay;
}

// One request against the renderer, keeping the buffer it wrote.
struct Rendition {
    ce_image_t image{};
    std::vector<uint8_t> bytes;

    uint64_t Hash() const {
        // FNV-1a over the bytes the renderer says the image occupies.
        uint64_t hash = 1469598103934665603ull;
        for (size_t i = 0; i < image.needed && i < bytes.size(); ++i) {
            hash ^= bytes[i];
            hash *= 1099511628211ull;
        }
        return hash;
    }

    // Near-opaque bright pixels: the panel's own backdrop is 72 % and its labels are grey, so pixels this opaque and
    // this bright are text, which is what a preview that stopped drawing the scene would lose first.
    size_t BrightPixels() const {
        size_t count = 0;
        for (uint32_t y = 0; y < image.height; ++y) {
            for (uint32_t x = 0; x < image.width; ++x) {
                const uint8_t* pixel =
                    bytes.data() + static_cast<size_t>(y) * image.stride + static_cast<size_t>(x) * 4u;
                if (pixel[3] > 200u && pixel[0] > 180u)
                    ++count;
            }
        }
        return count;
    }
};

// Queries the size first, as the header tells a client to, then renders into a buffer of exactly that size.
ce_status_t Render(const OverlayConfig& saved, const std::vector<SettingsEdit>& draft, OverlayPreviewSample sample,
                   uint32_t width, uint32_t height, Rendition& out) {
    ce_image_t query{};
    query.struct_size = sizeof(ce_image_t);
    const ce_status_t status =
        ce::engine::RenderOverlayPreview({saved, DefaultSensors()}, draft, sample, width, height, &query);
    if (status != CE_OK)
        return status;
    out.image = ce_image_t{};
    out.image.struct_size = sizeof(ce_image_t);
    out.bytes.assign(query.needed, 0);
    out.image.pixels = out.bytes.data();
    out.image.capacity = out.bytes.size();
    return ce::engine::RenderOverlayPreview({saved, DefaultSensors()}, draft, sample, width, height, &out.image);
}

// The straight-alpha form of a premultiplied canvas, written here rather than shared with the renderer: the
// comparison below is only worth something if the test converts on its own.
std::vector<uint8_t> StraightAlpha(const std::vector<uint32_t>& premultiplied, uint32_t width, uint32_t height,
                                   uint32_t stride) {
    std::vector<uint8_t> bytes(static_cast<size_t>(stride) * height, 0);
    for (uint32_t y = 0; y < height; ++y) {
        for (uint32_t x = 0; x < width; ++x) {
            const uint32_t source = premultiplied[static_cast<size_t>(y) * width + x];
            const uint32_t alpha = (source >> 24) & 0xFFu;
            uint8_t* pixel = bytes.data() + static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4u;
            pixel[3] = static_cast<uint8_t>(alpha);
            for (int channel = 0; channel < 3; ++channel) {
                const uint32_t value = (source >> (channel * 8)) & 0xFFu;
                const uint32_t straight = alpha == 0 ? 0u : (value * 255u + alpha / 2u) / alpha;
                pixel[channel] = static_cast<uint8_t>(straight);
            }
        }
    }
    return bytes;
}

TEST(OverlayPreviewHash, EachSampleRendersTheSamePixelsTwice) {
    const OverlayConfig saved = LoaderOverlay("");
    uint64_t hashes[std::size(kSamples)] = {};
    for (size_t index = 0; index < std::size(kSamples); ++index) {
        SCOPED_TRACE(index);
        Rendition first;
        Rendition second;
        ASSERT_EQ(Render(saved, {}, kSamples[index], kCanvasWidth, kCanvasHeight, first), CE_OK);
        ASSERT_EQ(Render(saved, {}, kSamples[index], kCanvasWidth, kCanvasHeight, second), CE_OK);
        EXPECT_EQ(first.image.width, kCanvasWidth);
        EXPECT_EQ(first.image.height, kCanvasHeight);
        EXPECT_EQ(first.image.needed, first.bytes.size());
        // Text really reached the pixels: a canvas with only the backdrop would not be a preview of a panel.
        EXPECT_GT(first.BrightPixels(), 200u);
        EXPECT_EQ(first.Hash(), second.Hash());
        hashes[index] = first.Hash();
    }
    // Each state is a picture of its own.
    EXPECT_NE(hashes[0], hashes[1]);
    EXPECT_NE(hashes[1], hashes[2]);
    EXPECT_NE(hashes[0], hashes[2]);
    EXPECT_NE(hashes[0], hashes[3]);
}

TEST(OverlayPreviewBuffer, TheBufferContractIsTheHeadersContract) {
    const OverlayConfig saved = LoaderOverlay("");

    // A NULL buffer with no capacity is the size query, and it has to answer everything a retry needs.
    ce_image_t query{};
    query.struct_size = sizeof(ce_image_t);
    ASSERT_EQ(ce::engine::RenderOverlayPreview({saved, DefaultSensors()}, {}, OverlayPreviewSample::Normal,
                                               kCanvasWidth, kCanvasHeight, &query),
              CE_OK);
    const uint32_t expectedStride = (kCanvasWidth * 4u + 15u) & ~15u;
    EXPECT_EQ(query.width, kCanvasWidth);
    EXPECT_EQ(query.height, kCanvasHeight);
    EXPECT_EQ(query.stride, expectedStride);
    EXPECT_EQ(query.needed, static_cast<size_t>(expectedStride) * kCanvasHeight);
    EXPECT_EQ(query.pixels, nullptr);

    // Too small: the answer names the size and leaves the caller's buffer alone.
    std::vector<uint8_t> tooSmall(query.needed - 1, 0xAB);
    ce_image_t small{};
    small.struct_size = sizeof(ce_image_t);
    small.pixels = tooSmall.data();
    small.capacity = tooSmall.size();
    EXPECT_EQ(ce::engine::RenderOverlayPreview({saved, DefaultSensors()}, {}, OverlayPreviewSample::Normal,
                                               kCanvasWidth, kCanvasHeight, &small),
              CE_E_BUFFER_TOO_SMALL);
    EXPECT_EQ(small.needed, query.needed);
    EXPECT_EQ(small.stride, expectedStride);
    EXPECT_EQ(tooSmall, std::vector<uint8_t>(query.needed - 1, 0xAB));

    // Exactly enough: the image, and a row's padding behind width * 4 is zeroed so `needed` bytes hash the same
    // twice.
    Rendition exact;
    ASSERT_EQ(Render(saved, {}, OverlayPreviewSample::Normal, kCanvasWidth, kCanvasHeight, exact), CE_OK);
    ASSERT_EQ(exact.image.stride, expectedStride);
    for (uint32_t y = 0; y < kCanvasHeight; ++y) {
        for (uint32_t padding = kCanvasWidth * 4u; padding < expectedStride; ++padding) {
            ASSERT_EQ(exact.bytes[static_cast<size_t>(y) * expectedStride + padding], 0) << "row " << y;
        }
    }

    // A larger capacity: the same pixels, and nothing written past `needed`.
    std::vector<uint8_t> larger(query.needed + 96, 0xCD);
    ce_image_t roomy{};
    roomy.struct_size = sizeof(ce_image_t);
    roomy.pixels = larger.data();
    roomy.capacity = larger.size();
    ASSERT_EQ(ce::engine::RenderOverlayPreview({saved, DefaultSensors()}, {}, OverlayPreviewSample::Normal,
                                               kCanvasWidth, kCanvasHeight, &roomy),
              CE_OK);
    EXPECT_EQ(std::vector<uint8_t>(larger.begin(), larger.begin() + static_cast<ptrdiff_t>(query.needed)), exact.bytes);
    EXPECT_EQ(std::vector<uint8_t>(larger.begin() + static_cast<ptrdiff_t>(query.needed), larger.end()),
              std::vector<uint8_t>(96, 0xCD));

    // A canvas a page must not be able to ask for: clamped per edge, and the size a page then has to provide.
    ce_image_t huge{};
    huge.struct_size = sizeof(ce_image_t);
    ASSERT_EQ(ce::engine::RenderOverlayPreview({saved, DefaultSensors()}, {}, OverlayPreviewSample::Normal, 65536,
                                               65536, &huge),
              CE_OK);
    EXPECT_EQ(huge.width, ce::engine::kOverlayPreviewMaxEdge);
    EXPECT_EQ(huge.height, ce::engine::kOverlayPreviewMaxEdge);
    EXPECT_EQ(huge.needed, static_cast<size_t>(huge.stride) * huge.height);

    // No canvas at all is an argument error, not an empty image.
    ce_image_t none{};
    none.struct_size = sizeof(ce_image_t);
    EXPECT_EQ(ce::engine::RenderOverlayPreview({saved, DefaultSensors()}, {}, OverlayPreviewSample::Normal, 0,
                                               kCanvasHeight, &none),
              CE_E_INVALID_ARGUMENT);
}

TEST(OverlayPreviewBuffer, ADisabledOverlayPaintsNothing) {
    const OverlayConfig saved = LoaderOverlay("enabled=false\n");
    Rendition image;
    ASSERT_EQ(Render(saved, {}, OverlayPreviewSample::Normal, kCanvasWidth, kCanvasHeight, image), CE_OK);
    for (const uint8_t byte : image.bytes)
        ASSERT_EQ(byte, 0);
}

TEST(OverlayPreviewDraft, OnePendingValueChangesThePixels) {
    const OverlayConfig saved = LoaderOverlay("");
    Rendition baseline;
    ASSERT_EQ(Render(saved, {}, OverlayPreviewSample::Normal, kCanvasWidth, kCanvasHeight, baseline), CE_OK);

    // The backdrop is what a page changes first, and it is in every pixel.
    std::vector<SettingsEdit> darker{{"Overlay", "bg_alpha", std::string("0.20")}};
    Rendition drafted;
    ASSERT_EQ(Render(saved, darker, OverlayPreviewSample::Normal, kCanvasWidth, kCanvasHeight, drafted), CE_OK);
    EXPECT_NE(baseline.Hash(), drafted.Hash());

    // The draft applies the value instead of the saved one: rendering the settings a commit would publish gives the
    // draft's pixels, which is the promise a page previews on.
    const OverlayConfig committed = LoaderOverlay("bg_alpha=0.20\n");
    Rendition committedImage;
    ASSERT_EQ(Render(committed, {}, OverlayPreviewSample::Normal, kCanvasWidth, kCanvasHeight, committedImage), CE_OK);
    EXPECT_EQ(drafted.Hash(), committedImage.Hash());

    // A key no preview element draws changes nothing, so a page cannot see a difference the overlay does not have.
    std::vector<SettingsEdit> unrelated{{"Overlay", "text_update_interval", std::string("1000")}};
    Rendition unchanged;
    ASSERT_EQ(Render(saved, unrelated, OverlayPreviewSample::Normal, kCanvasWidth, kCanvasHeight, unchanged), CE_OK);
    EXPECT_EQ(baseline.Hash(), unchanged.Hash());

    // Removing a key previews the loader's default for it, because that is what the commit would publish.
    const OverlayConfig lighter = LoaderOverlay("bg_alpha=0.40\n");
    std::vector<SettingsEdit> removed{{"Overlay", "bg_alpha", std::nullopt}};
    Rendition afterRemoval;
    ASSERT_EQ(Render(lighter, removed, OverlayPreviewSample::Normal, kCanvasWidth, kCanvasHeight, afterRemoval), CE_OK);
    EXPECT_EQ(afterRemoval.Hash(), baseline.Hash());
}

TEST(OverlayPreviewDraft, ThePreviewResolvesAValueTheWayTheLoaderDoes) {
    // One value per rule the resolver mirrors: booleans, the exact position names, bounded numbers, the layout and
    // font names, the palette parser and the two "auto" spellings. The loader's own answer is the expectation, so a
    // loader change this file does not follow fails here.
    const struct {
        const char* key;
        const char* value;
    } cases[] = {
        {"enabled", "off"},
        {"position", "TopCenter"},
        {"position", "BottomCenter"},
        {"position", "LeftCenter"},
        {"position", "RightCenter"},
        {"position", "BottomRight"},
        {"position", "bottomright"},
        {"padding", "24"},
        {"padding", "abc"},
        {"layout", "meters"},
        {"layout", "strip"},
        {"layout", "strip_vertical"},
        {"layout", "sideways"},
        {"font", "Consolas"},
        {"font", "auto"},
        {"font_weight", "600"},
        {"font_weight", "auto"},
        {"scale", "135"},
        {"scale", "75"},
        {"scale", "40"},
        {"scale", "400"},
        {"font_size", "18.5"},
        {"frametime_source", "presentation"},
        {"frametime_source", "display_change"},
        {"bg_color", "#204060"},
        {"bg_color", "204060"},
        {"bg_color", "zzzzzz"},
        {"bg_alpha", "0,5"},
        {"fps_color", "#FFFFFF"},
        {"cpu_color", "#101010"},
        {"gpu_color", "#202020"},
        {"ram_color", "#303030"},
        {"vram_color", "#404040"},
        {"frametime_color", "#505050"},
        {"text_color", "#606060"},
        {"text_outline", "false"},
        {"text_outline_color", "#707070"},
        {"text_outline_thickness", "2.5"},
        {"text_outline_thickness", "40"},
        {"rounded_corners", "3"},
        {"rounded_corners", "-1"},
        {"load_color_low", "#808080"},
        {"load_color_med", "#909090"},
        {"load_color_high", "auto"},
        {"gpu_color", "AUTO"},
        {"gpu_color", "green"},
        {"show_fps", "no"},
        {"show_cpu", "0"},
        {"show_gpu", "yes"},
        {"show_ram", "on"},
        {"show_vram", "false"},
        {"show_recording", "off"},
        {"warn_not_recording", "true"},
        {"show_fg", "false"},
        {"show_system_latency", "no"},
        {"show_frametime", "false"},
    };
    const OverlayConfig defaults = LoaderOverlay("");
    for (const auto& item : cases) {
        SCOPED_TRACE(std::string(item.key) + "=" + item.value);
        const OverlayConfig expected = LoaderOverlay(std::string(item.key) + "=" + item.value + "\n");
        OverlayConfig actual;
        ce::engine::ResolveOverlayPreviewConfig(defaults, {{"Overlay", item.key, std::string(item.value)}}, actual);
        EXPECT_EQ(expected.showOverlay, actual.showOverlay);
        EXPECT_EQ(static_cast<int>(expected.position), static_cast<int>(actual.position));
        EXPECT_EQ(expected.padding, actual.padding);
        EXPECT_EQ(static_cast<int>(expected.layout), static_cast<int>(actual.layout));
        EXPECT_EQ(std::string(expected.fontName), std::string(actual.fontName));
        EXPECT_EQ(expected.fontWeight, actual.fontWeight);
        EXPECT_EQ(expected.scalePercent, actual.scalePercent);
        EXPECT_EQ(static_cast<uint32_t>(expected.frameTimeSource), static_cast<uint32_t>(actual.frameTimeSource));
        EXPECT_EQ(expected.bgColor, actual.bgColor);
        EXPECT_FLOAT_EQ(expected.bgAlpha, actual.bgAlpha);
        EXPECT_EQ(expected.fpsColor, actual.fpsColor);
        EXPECT_EQ(expected.cpuColor, actual.cpuColor);
        EXPECT_EQ(expected.gpuColor, actual.gpuColor);
        EXPECT_EQ(expected.ramColor, actual.ramColor);
        EXPECT_EQ(expected.vramColor, actual.vramColor);
        EXPECT_EQ(expected.frametimeColor, actual.frametimeColor);
        EXPECT_EQ(expected.textColor, actual.textColor);
        EXPECT_EQ(expected.textOutline, actual.textOutline);
        EXPECT_EQ(expected.textOutlineColor, actual.textOutlineColor);
        EXPECT_FLOAT_EQ(expected.textOutlineThickness, actual.textOutlineThickness);
        EXPECT_FLOAT_EQ(expected.roundedCorners, actual.roundedCorners);
        EXPECT_EQ(expected.loadColorLow, actual.loadColorLow);
        EXPECT_EQ(expected.loadColorMed, actual.loadColorMed);
        EXPECT_EQ(expected.loadColorHigh, actual.loadColorHigh);
        EXPECT_EQ(expected.showFPS, actual.showFPS);
        EXPECT_EQ(expected.showFrameTime, actual.showFrameTime);
        EXPECT_EQ(expected.showCPU, actual.showCPU);
        EXPECT_EQ(expected.showGPU, actual.showGPU);
        EXPECT_EQ(expected.showRAM, actual.showRAM);
        EXPECT_EQ(expected.showVRAM, actual.showVRAM);
        EXPECT_EQ(expected.showRecording, actual.showRecording);
        EXPECT_EQ(expected.warnNotRecording, actual.warnNotRecording);
        EXPECT_EQ(expected.showFG, actual.showFG);
        EXPECT_EQ(expected.showSystemLatency, actual.showSystemLatency);
    }
}

TEST(OverlayPreviewComposite, TheHookRoutePaintsTheSamePixels) {
    const OverlayConfig saved = LoaderOverlay("");
    for (const OverlayPreviewSample sample : kSamples) {
        SCOPED_TRACE(static_cast<int>(sample));
        Rendition preview;
        ASSERT_EQ(Render(saved, {}, sample, kCanvasWidth, kCanvasHeight, preview), CE_OK);

        // The hook's route: its own renderer and atlas, the same scene and placement the preview built, then the
        // incremental composite the DirectDraw overlay presents through.
        CustomOverlay::CpuRasterBackend backend;
        CustomOverlay::Renderer renderer;
        ASSERT_TRUE(renderer.Initialize(&backend, 1.0f, ce::overlay_panel::FontFrom(saved)));
        const ce::overlay_panel::RendererMeasure measure(renderer);
        ce::engine::OverlayPreviewPaint paint;
        ASSERT_TRUE(ce::engine::BuildOverlayPreviewPaint({saved, DefaultSensors()}, sample,
                                                         static_cast<int>(kCanvasWidth),
                                                         static_cast<int>(kCanvasHeight), measure, paint));

        renderer.BeginFrame(static_cast<int>(kCanvasWidth), static_cast<int>(kCanvasHeight));
        ce::overlay_panel::DrawScene(renderer, paint.scene, paint.x, paint.y, paint.style);
        if (paint.scene.graph.valid) {
            renderer.DrawFrameTimeGraph(paint.x + paint.scene.graph.x, paint.y + paint.scene.graph.y,
                                        paint.scene.graph.width, paint.scene.graph.height, paint.graphSamples,
                                        paint.graphSampleCount, paint.graphMinMs, paint.graphMaxMs, paint.graphColor);
        }
        renderer.EndFrame();

        ce::overlay_cpu_raster::FontAtlasView atlas;
        atlas.pixels = renderer.GetFont()->GetTextureData();
        atlas.width = renderer.GetFont()->GetTextureWidth();
        atlas.height = renderer.GetFont()->GetTextureHeight();
        ce::overlay_cpu_raster::Target target;
        target.width = static_cast<int>(kCanvasWidth);
        target.height = static_cast<int>(kCanvasHeight);
        ce::overlay_cpu_raster::CommandCache cache;
        ce::overlay_cpu_raster::RasterStats stats;
        ce::overlay_cpu_raster::PixelRect changed;
        ASSERT_TRUE(ce::overlay_cpu_raster::UpdateCommandCache(cache, renderer.GetVertices(), renderer.GetIndices(),
                                                               renderer.GetCommands(), atlas, target, stats, changed));
        renderer.Shutdown();

        const std::vector<uint8_t> hooked =
            StraightAlpha(cache.composed, kCanvasWidth, kCanvasHeight, preview.image.stride);
        EXPECT_EQ(hooked, preview.bytes);
    }
}

TEST(OverlayPreviewDraft, TheAccessorCopiesOnlyItsOwnSection) {
    ce_settings_edit edit;
    edit.edits = {{"Overlay", "bg_alpha", std::string("0.2")},
                  {"Video", "fps", std::string("60")},
                  {" overlay ", "layout", std::nullopt}};
    std::vector<SettingsEdit> pending = ce::capi::PendingSectionEdits(edit, "Overlay");
    ASSERT_EQ(pending.size(), 2u);
    EXPECT_EQ(pending[0].key, "bg_alpha");
    if (!pending[0].value)
        FAIL() << "pending[0].value has no value";
    EXPECT_EQ(*pending[0].value, "0.2");
    // A removal is pending too: the renderer has to see it to preview the loader's default.
    EXPECT_EQ(pending[1].key, "layout");
    EXPECT_FALSE(pending[1].value.has_value());

    // The copies are the caller's. Writing to one cannot reach the edit a client still owns.
    pending[0].value->assign("0.9");
    if (!edit.edits[0].value)
        FAIL() << "edit.edits[0].value has no value";
    EXPECT_EQ(*edit.edits[0].value, "0.2");
}

}  // namespace
