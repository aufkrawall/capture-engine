// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// Every [Overlay] setting that is about the picture changes the picture. Nine of them - the corner radius, the
// outline's width, the colors of the hardware names and of the load steps - were read, shown on the settings page and
// drawn nowhere (found 2026-12-10), because no test asked the question for all of them at once.
#include "common/config/config.h"
#include "common/config/config_schema.h"
#include "common/overlay/custom_overlay_cpu_raster_backend.h"
#include "common/overlay/glyph_outline.h"
#include "common/overlay/overlay_cpu_raster.h"
#include "common/overlay/overlay_panel_draw.h"
#include "runtime/core/overlay_preview.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace {

using ce::engine::OverlayPreviewSample;
using ce::runtime::SettingsEdit;

constexpr uint32_t kWidth = 640;
constexpr uint32_t kHeight = 360;

// Every sensor on its default, auto.
const HardwareSensorsConfig& DefaultSensors() {
    static const HardwareSensorsConfig sensors;
    return sensors;
}

OverlayConfig LoaderOverlay(const std::string& overlayIni) {
    AppConfig config;
    LoadConfigFromDocument(ce::config_text::ParseUtf8Ini("[Overlay]\n" + overlayIni), config, "");
    return config.overlay;
}

struct Picture {
    std::vector<uint8_t> bytes;
    uint32_t stride = 0;
    bool Holds(uint32_t rgb) const {
        for (size_t i = 0; i + 3 < bytes.size(); i += 4) {
            if (bytes[i + 3] == 0xFF && bytes[i + 2] == ((rgb >> 16) & 0xFF) && bytes[i + 1] == ((rgb >> 8) & 0xFF) &&
                bytes[i] == (rgb & 0xFF))
                return true;
        }
        return false;
    }
    uint8_t Alpha(uint32_t x, uint32_t y) const {
        return bytes[static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4u + 3u];
    }
};

Picture Preview(const OverlayConfig& saved, const std::vector<SettingsEdit>& draft, OverlayPreviewSample sample) {
    ce_image_t image{};
    image.struct_size = sizeof(image);
    EXPECT_EQ(ce::engine::RenderOverlayPreview({saved, DefaultSensors()}, draft, sample, kWidth, kHeight, &image),
              CE_OK);
    Picture picture;
    picture.bytes.assign(image.needed, 0);
    picture.stride = image.stride;
    image.pixels = picture.bytes.data();
    image.capacity = picture.bytes.size();
    EXPECT_EQ(ce::engine::RenderOverlayPreview({saved, DefaultSensors()}, draft, sample, kWidth, kHeight, &image),
              CE_OK);
    return picture;
}

// A value other than the default for every key that is about the picture.
const std::map<std::string, std::string>& OtherValues() {
    static const std::map<std::string, std::string> values = {
        {"enabled", "false"},
        {"position", "BottomRight"},
        {"padding", "40"},
        {"layout", "list"},
        {"font", "Consolas"},
        {"font_weight", "900"},
        {"scale", "145"},
        {"rounded_corners", "0"},
        {"frametime_source", "presentation"},
        {"text_color", "FF00FF"},
        {"text_outline", "false"},
        {"text_outline_color", "FF0000"},
        {"text_outline_thickness", "4"},
        {"bg_color", "0000FF"},
        {"bg_alpha", "0.2"},
        {"fps_color", "FF0000"},
        {"frametime_color", "FF0000"},
        {"cpu_color", "FF0000"},
        {"gpu_color", "FF0000"},
        {"ram_color", "FF0000"},
        {"vram_color", "FF0000"},
        {"load_color_low", "FF0000"},
        {"load_color_med", "FF0000"},
        {"load_color_high", "FF0000"},
        {"show_fps", "false"},
        {"show_frametime", "false"},
        {"show_cpu", "false"},
        {"show_gpu", "false"},
        {"show_ram", "false"},
        {"show_vram", "false"},
        {"show_recording", "false"},
        {"show_fg", "false"},
        {"show_system_latency", "false"},
        {"warn_not_recording", "true"},
    };
    return values;
}

// What the preview cannot show, and why.
const std::set<std::string>& NotInThePicture() {
    static const std::set<std::string> keys = {
        "capture_include_overlay",               // which frame a recording takes
        "screenshot_include_overlay",            // which frame a screenshot takes
        "capture_include_third_party_overlays",  // other programs' drawing
        "screenshot_include_third_party_overlays",
        "text_update_interval",  // when the text changes
        "hdr_paper_white",       // the brightness on an HDR display
        "copy_queue_priority",   // a D3D12 queue
    };
    return keys;
}

TEST(OverlaySettingsApplied, EverySettingAboutThePictureChangesIt) {
    const OverlayConfig defaults = LoaderOverlay("");
    const OverlayPreviewSample samples[] = {OverlayPreviewSample::Normal, OverlayPreviewSample::FrameGeneration,
                                            OverlayPreviewSample::EncoderOverload, OverlayPreviewSample::Idle};
    std::vector<Picture> before;
    for (const OverlayPreviewSample sample : samples)
        before.push_back(Preview(defaults, {}, sample));
    size_t checked = 0;
    for (const ce::config::SchemaEntry& entry : ce::config::SchemaEntries()) {
        if (std::strcmp(entry.section, "Overlay") != 0 || NotInThePicture().count(entry.key) != 0)
            continue;
        SCOPED_TRACE(entry.key);
        const auto other = OtherValues().find(entry.key);
        ASSERT_NE(other, OtherValues().end()) << "a new setting: give it a value here, or say why no picture shows it";
        bool changed = false;
        for (size_t i = 0; i < std::size(samples) && !changed; ++i)
            changed = Preview(defaults, {{"Overlay", entry.key, other->second}}, samples[i]).bytes != before[i].bytes;
        EXPECT_TRUE(changed) << "this setting does nothing";
        ++checked;
    }
    EXPECT_EQ(checked, OtherValues().size()) << "a value above names a key the schema does not have";
}

// The sensors decide which readings the rows have, so a switched-off one leaves the picture like it leaves the game's,
// and one that is off by default enters it.
TEST(OverlaySettingsApplied, ASwitchedSensorEntersOrLeavesThePicture) {
    const std::set<std::string> notInThePicture = {"backend", "poll_interval_ms"};  // where a reading comes from, when
    const OverlayConfig overlay = LoaderOverlay("layout=list\n");
    const Picture all = Preview(overlay, {}, OverlayPreviewSample::Normal);
    size_t checked = 0;
    for (const ce::config::SchemaEntry& entry : ce::config::SchemaEntries()) {
        if (std::strcmp(entry.section, "HardwareSensors") != 0 || notInThePicture.count(entry.key) != 0)
            continue;
        SCOPED_TRACE(entry.key);
        const std::string other = std::strcmp(entry.default_text, "off") == 0 ? "Auto" : "Off";
        EXPECT_NE(Preview(overlay, {{"HardwareSensors", entry.key, other}}, OverlayPreviewSample::Normal).bytes,
                  all.bytes);
        EXPECT_EQ(Preview(overlay, {{"HardwareSensors", entry.key, other}, {"HardwareSensors", entry.key, std::nullopt}},
                          OverlayPreviewSample::Normal)
                      .bytes,
                  all.bytes)
            << "a removed key is its default again";
        ++checked;
    }
    EXPECT_EQ(checked, 12u);
}

TEST(OverlaySettingsApplied, AColorReachesItsOwnTextInEveryLayout) {
    const struct {
        const char* key;
        OverlayPreviewSample sample;
    } cases[] = {
        {"gpu_color", OverlayPreviewSample::Normal},
        {"cpu_color", OverlayPreviewSample::Normal},
        {"ram_color", OverlayPreviewSample::Normal},
        {"vram_color", OverlayPreviewSample::Normal},
        {"load_color_low", OverlayPreviewSample::Normal},   // CPU 14%
        {"load_color_med", OverlayPreviewSample::Normal},   // GPU 60%
        {"load_color_high", OverlayPreviewSample::EncoderOverload},
    };
    for (const char* layout : {"hero", "list", "meters", "strip"}) {
        const OverlayConfig saved = LoaderOverlay(std::string("layout=") + layout + "\n");
        for (const auto& item : cases) {
            SCOPED_TRACE(std::string(layout) + " " + item.key);
            EXPECT_FALSE(Preview(saved, {}, item.sample).Holds(0x12F0E7));
            EXPECT_TRUE(Preview(saved, {{"Overlay", item.key, std::string("12F0E7")}}, item.sample).Holds(0x12F0E7));
        }
    }
}

// auto keeps the overlay's own scheme: one hue per hardware name, and a load that speaks up only when it is high.
TEST(OverlaySettingsApplied, AutomaticColorsFollowTheText) {
    const OverlayConfig defaults = LoaderOverlay("");
    EXPECT_EQ(defaults.gpuColor, 0u);
    EXPECT_EQ(defaults.loadColorHigh, 0u);
    const OverlayConfig spelled = LoaderOverlay("gpu_color=AUTO\nload_color_low=\nram_color=red\n");
    EXPECT_EQ(spelled.gpuColor, 0u);
    EXPECT_EQ(spelled.loadColorLow, 0u);
    EXPECT_EQ(spelled.ramColor, 0u) << "a value that is no color is the default, like everywhere";
    EXPECT_EQ(LoaderOverlay("cpu_color=000000\n").cpuColor, 0xFF000000u) << "black is a color, not automatic";
    const Picture pink =
        Preview(defaults, {{"Overlay", "text_color", std::string("FF66CC")}}, OverlayPreviewSample::Idle);
    EXPECT_FALSE(pink.Holds(0xFFFFFF)) << "a value or a load kept the old text color";
}

TEST(OverlaySettingsApplied, EveryHardwareNameHasItsOwnAutomaticColorInEveryLayout) {
    const struct {
        const char* key;
        uint32_t color;
    } names[] = {{"gpu_color", 0x76E094}, {"cpu_color", 0x8CC4FF}, {"vram_color", 0xFFA366}, {"ram_color", 0xE0B0FF}};
    for (const char* layout : {"hero", "list", "meters", "strip"}) {
        const OverlayConfig saved = LoaderOverlay(std::string("layout=") + layout + "\n");
        const Picture automatic = Preview(saved, {}, OverlayPreviewSample::Normal);
        for (const auto& name : names) {
            SCOPED_TRACE(std::string(layout) + " " + name.key);
            EXPECT_TRUE(automatic.Holds(name.color));
            EXPECT_FALSE(Preview(saved, {{"Overlay", name.key, std::string("12F0E7")}}, OverlayPreviewSample::Normal)
                             .Holds(name.color))
                << "a color of its own replaces the automatic one";
        }
    }
}

TEST(OverlaySettingsApplied, TheScaleGrowsTheCornersWithTheText) {
    OverlayConfig config = LoaderOverlay("rounded_corners=8\n");
    EXPECT_FLOAT_EQ(ce::overlay_panel::StyleFrom(config, 1.5f).cornerRadius, 12.0f);
    EXPECT_EQ(ce::overlay_panel::StyleFrom(config, 1.0f).outline, 0xFF000000u);
    config.textOutline = false;
    EXPECT_EQ(ce::overlay_panel::StyleFrom(config, 1.0f).outline, 0u);
    EXPECT_FLOAT_EQ(ce::overlay_panel::FontFrom(config).outlineThickness, 1.5f) << "switching it on needs no new atlas";
}

// ---- The corners ---------------------------------------------------------------------------------------------------

std::vector<uint32_t> Draw(void (*draw)(CustomOverlay::Renderer&), int width, int height, size_t* commands = nullptr) {
    CustomOverlay::CpuRasterBackend backend;
    CustomOverlay::Renderer renderer;
    EXPECT_TRUE(renderer.Initialize(&backend, 1.0f));
    renderer.BeginFrame(width, height);
    draw(renderer);
    renderer.EndFrame();
    ce::overlay_cpu_raster::FontAtlasView atlas;
    atlas.pixels = renderer.GetFont()->GetTextureData();
    atlas.width = renderer.GetFont()->GetTextureWidth();
    atlas.height = renderer.GetFont()->GetTextureHeight();
    ce::overlay_cpu_raster::Target target;
    target.width = width;
    target.height = height;
    std::vector<uint32_t> pixels;
    EXPECT_TRUE(ce::overlay_cpu_raster::Rasterize(renderer.GetVertices(), renderer.GetIndices(), renderer.GetCommands(),
                                                  atlas, target, pixels));
    if (commands)
        *commands = renderer.GetCommands().size();
    return pixels;
}

TEST(OverlayRoundedRect, TheCornersAreRoundAndTheSidesStaySharp) {
    size_t commands = 0;
    const std::vector<uint32_t> pixels = Draw(
        [](CustomOverlay::Renderer& renderer) { renderer.DrawRoundedRectFilled(4, 4, 40, 30, 8, 0xB8000000u); }, 48, 38,
        &commands);
    EXPECT_EQ(commands, 1u);
    const auto alpha = [&](int x, int y) { return static_cast<int>(pixels[static_cast<size_t>(y) * 48 + x] >> 24); };
    for (const auto& [x, y] : {std::pair{4, 4}, {43, 4}, {4, 33}, {43, 33}})
        EXPECT_EQ(alpha(x, y), 0) << x << "," << y << ": the corner's own pixel is outside the curve";
    for (const auto& [x, y] : {std::pair{24, 4}, {24, 33}, {4, 18}, {43, 18}, {24, 18}})
        EXPECT_NEAR(alpha(x, y), 0xB8, 2) << x << "," << y << ": a side's first pixel is full";
    for (const auto& [x, y] : {std::pair{24, 3}, {24, 34}, {3, 18}, {44, 18}})
        EXPECT_EQ(alpha(x, y), 0) << x << "," << y << ": nothing bleeds past a side";
    // The curve is blended: somewhere on the diagonal a pixel is neither full nor empty, and no pixel is drawn twice.
    bool blended = false;
    int brightest = 0;
    for (int y = 0; y < 38; ++y) {
        for (int x = 0; x < 48; ++x) {
            brightest = (std::max)(brightest, alpha(x, y));
            blended = blended || (alpha(x, y) > 0x20 && alpha(x, y) < 0x98);
        }
    }
    EXPECT_TRUE(blended);
    EXPECT_LE(brightest, 0xB9) << "overlapping triangles would add up";
    // The four corners are one corner mirrored.
    for (int y = 4; y < 12; ++y) {
        for (int x = 4; x < 12; ++x) {
            EXPECT_NEAR(alpha(x, y), alpha(47 - x, y), 2) << x << "," << y;
            EXPECT_NEAR(alpha(x, y), alpha(x, 37 - y), 2) << x << "," << y;
        }
    }
}

TEST(OverlayRoundedRect, ARadiusOfZeroIsOneQuadAndAHugeOneIsLimited) {
    CustomOverlay::CpuRasterBackend backend;
    CustomOverlay::Renderer renderer;
    ASSERT_TRUE(renderer.Initialize(&backend, 1.0f));
    renderer.BeginFrame(100, 100);
    renderer.DrawRoundedRectFilled(0, 0, 50, 20, 0.0f, 0xFF000000u);
    EXPECT_EQ(renderer.GetVertices().size(), 4u);
    renderer.DrawRoundedRectFilled(0, 0, 50, 20, 1000.0f, 0xFF000000u);
    for (const CustomOverlay::DrawVertex& vertex : renderer.GetVertices()) {
        EXPECT_GE(vertex.x, -0.51f);
        EXPECT_LE(vertex.x, 50.51f);
        EXPECT_GE(vertex.y, -0.51f);
        EXPECT_LE(vertex.y, 20.51f);
    }
    EXPECT_LE(renderer.GetVertices().size(), 4u + 200u) << "a large radius does not buy unbounded geometry";
    renderer.EndFrame();
}

// ---- The outline ---------------------------------------------------------------------------------------------------

TEST(OverlayGlyphOutline, AShapeGrowsByTheRadiusInEveryDirection) {
    const uint8_t dot[1] = {255};
    const int padding = ce::glyph_outline::PaddingFor(1.5f);
    ASSERT_EQ(padding, 2);
    uint8_t grown[25] = {};
    ce::glyph_outline::Grow(dot, 1, 1, 1, 1.5f, grown, 5, 1);
    const uint8_t expected[25] = {
        0,   67,  128, 67,  0,    //
        67,  255, 255, 255, 67,   //
        128, 255, 255, 255, 128,  //
        67,  255, 255, 255, 67,   //
        0,   67,  128, 67,  0,
    };
    for (int i = 0; i < 25; ++i)
        EXPECT_NEAR(grown[i], expected[i], 1) << i;
}

TEST(OverlayGlyphOutline, TheWidthFollowsTheScaleUpToAThirdOfTheText) {
    EXPECT_FLOAT_EQ(ce::glyph_outline::RadiusFor(1.5f, 2.0f, 28), 3.0f);
    EXPECT_FLOAT_EQ(ce::glyph_outline::RadiusFor(32.0f, 1.0f, 15), 5.0f);
    EXPECT_FLOAT_EQ(ce::glyph_outline::RadiusFor(0.0f, 1.0f, 14), 0.0f);
    EXPECT_EQ(ce::glyph_outline::PaddingFor(0.0f), 0);
}

TEST(OverlayGlyphOutline, TheAtlasHoldsABorderPerGlyphAndTheTextItselfIsUnchanged) {
    CustomOverlay::FontAtlas plain;
    CustomOverlay::FontAtlas bordered;
    ASSERT_TRUE(plain.Initialize("Segoe UI", 14, 1.0f));
    ASSERT_TRUE(bordered.Initialize("Segoe UI", 14, 1.0f, 0, false, 1.5f));
    for (const char c : std::string("0123456789WgM%/")) {
        SCOPED_TRACE(c);
        const CustomOverlay::Glyph* glyph = bordered.GetGlyph(c);
        const CustomOverlay::Glyph* outline = bordered.GetOutline(c);
        EXPECT_EQ(plain.GetOutline(c)->width, 0);
        EXPECT_EQ(plain.GetGlyph(c)->xAdvance, glyph->xAdvance);
        EXPECT_EQ(plain.GetGlyph(c)->width, glyph->width);
        EXPECT_EQ(outline->width, glyph->width + 4);
        EXPECT_EQ(outline->height, glyph->height + 4);
        EXPECT_EQ(outline->xOffset, glyph->xOffset - 2);
        EXPECT_EQ(outline->yOffset, glyph->yOffset - 2);
        EXPECT_FALSE(bordered.GetOutlineSpans(c).empty()) << "the backend that draws text as geometry needs them too";
        // Under every covered texel of the glyph the border is at least as covered, or the text would lose its edge.
        const auto alpha = [&](int x, int y) {
            return bordered.GetTextureData()[(static_cast<size_t>(y) * bordered.GetTextureWidth() + x) * 4u + 3u];
        };
        for (int y = 0; y < glyph->height; ++y) {
            for (int x = 0; x < glyph->width; ++x)
                EXPECT_GE(alpha(outline->x + x + 2, outline->y + y + 2), alpha(glyph->x + x, glyph->y + y));
        }
    }
    EXPECT_EQ(bordered.GetOutline(' ')->width, 0);
}

TEST(OverlayGlyphOutline, TheWidestBorderLosesNoText) {
    for (const float scale : {1.0f, 2.0f}) {
        CustomOverlay::FontAtlas atlas;
        ASSERT_TRUE(atlas.Initialize("Segoe UI", 14, scale, 0, false, 32.0f));
        for (const auto size : {CustomOverlay::TextSize::Base, CustomOverlay::TextSize::Hero}) {
            for (char c = '0'; c <= '9'; ++c) {
                EXPECT_GT(atlas.GetGlyph(c, size)->width, 0) << c;
                EXPECT_GT(atlas.GetOutline(c, size)->width, 0) << c;
            }
        }
    }
}

TEST(OverlaySettingsApplied, ScaleLoadsBoundedPercentAndFallsBackToLegacyFontSize) {
    EXPECT_EQ(LoaderOverlay("scale=137\n").scalePercent, 137);
    EXPECT_EQ(LoaderOverlay("scale=49\n").scalePercent, 100);
    EXPECT_EQ(LoaderOverlay("scale=301\n").scalePercent, 100);
    // Legacy font_size converts silently when scale is absent (28 px at 14 px base = 200%).
    EXPECT_EQ(LoaderOverlay("font_size=28\n").scalePercent, 200);
    // Explicit scale takes precedence over legacy font_size.
    EXPECT_EQ(LoaderOverlay("scale=85\nfont_size=28\n").scalePercent, 85);
}

}  // namespace
