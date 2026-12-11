#include "overlay_panel_draw.h"

namespace ce::overlay_panel {

namespace {

using CustomOverlay::ColorRGBA;
using CustomOverlay::TextSize;

TextSize ToTextSize(Size size) {
    switch (size) {
        case Size::Small:
            return TextSize::Small;
        case Size::Hero:
            return TextSize::Hero;
        case Size::Base:
            break;
    }
    return TextSize::Base;
}

// The colors were chosen for contrast on the darkest and brightest scenes under the default panel: over a white scene at
// 60% the labels and the four hardware names keep 3:1 before the text border adds to it. Pure red would not. Each piece of
// hardware has a hue of its own, so a value is found by color, and none of them is a hue a state uses.
uint32_t ToneColor(Tone tone, const SceneStyle& style) {
    switch (tone) {
        case Tone::Value:
            return style.value;
        case Tone::Label:
            return ColorRGBA(0xB9, 0xBE, 0xC6);
        case Tone::Unit:
            return ColorRGBA(0xA6, 0xAC, 0xB5);
        case Tone::Fps:
            return style.fps;
        case Tone::FgStatus:
            return ColorRGBA(0x5F, 0xE6, 0xFF);
        case Tone::Good:
            return ColorRGBA(0x7C, 0xE3, 0x8B);
        case Tone::Warn:
            return ColorRGBA(0xFF, 0xC1, 0x42);
        case Tone::Crit:
            return ColorRGBA(0xFF, 0x5F, 0x52);
        case Tone::OnChip:
            return ColorRGBA(0xFF, 0xFF, 0xFF);
        case Tone::Replay:
            // Replay Buffer: teal reads as neither the recording red nor a warning, so a
            // buffered session cannot be mistaken for either.
            return ColorRGBA(0x35, 0xD6, 0xC4);
        case Tone::GpuName:
            return style.gpu ? style.gpu : ColorRGBA(0x76, 0xE0, 0x94);
        case Tone::CpuName:
            return style.cpu ? style.cpu : ColorRGBA(0x8C, 0xC4, 0xFF);
        case Tone::RamName:
            return style.ram ? style.ram : ColorRGBA(0xE0, 0xB0, 0xFF);
        case Tone::VramName:
            return style.vram ? style.vram : ColorRGBA(0xFF, 0xA3, 0x66);
        case Tone::LoadLow:
            return style.loadLow ? style.loadLow : style.value;
        case Tone::LoadMedium:
            return style.loadMedium ? style.loadMedium : style.value;
        case Tone::LoadHigh:
            return style.loadHigh ? style.loadHigh : ToneColor(Tone::Warn, style);
    }
    return style.value;
}

uint32_t FillColor(Fill fill, const SceneStyle& style) {
    switch (fill) {
        case Fill::Chip:
            return ColorRGBA(0xC9, 0x26, 0x1B);
        case Fill::BarTrack:
            return ColorRGBA(0xFF, 0xFF, 0xFF, 0x33);
        case Fill::BarValue:
            return style.value;
        case Fill::BarWarn:
            return ToneColor(Tone::Warn, style);
        case Fill::BarCrit:
            return ToneColor(Tone::Crit, style);
        case Fill::BarLoadLow:
            return ToneColor(Tone::LoadLow, style);
        case Fill::BarLoadMedium:
            return ToneColor(Tone::LoadMedium, style);
        case Fill::BarLoadHigh:
            return ToneColor(Tone::LoadHigh, style);
        case Fill::BarMark:
            return style.fps;
        case Fill::Rule:
            return ColorRGBA(0xFF, 0xFF, 0xFF, 0x38);
    }
    return style.value;
}

}  // namespace

float RendererMeasure::Width(const char* text, Size size) const {
    return renderer_.TextWidth(text, ToTextSize(size));
}

FontMetrics RendererMeasure::Font(Size size) const {
    const CustomOverlay::TextSizeMetrics& metrics = renderer_.GetTextMetrics(ToTextSize(size));
    FontMetrics font;
    font.pixelSize = static_cast<float>(metrics.pixelSize);
    font.ascent = static_cast<float>(metrics.ascent);
    font.digitHeight = static_cast<float>(metrics.digitHeight);
    return font;
}

SceneStyle StyleFrom(const OverlayConfig& config, float dpiScale) {
    SceneStyle style;
    const uint32_t backgroundAlpha = static_cast<uint8_t>(config.bgAlpha * 255.0f);
    style.background = (backgroundAlpha << 24) | (config.bgColor & 0x00FFFFFFu);
    style.value = config.textColor ? config.textColor : CustomOverlay::Colors::White;
    style.fps = config.fpsColor ? config.fpsColor : CustomOverlay::Colors::White;
    if (config.textOutline)
        style.outline = config.textOutlineColor ? config.textOutlineColor : CustomOverlay::Colors::Black;
    style.cornerRadius = config.roundedCorners * dpiScale;
    style.gpu = config.gpuColor;
    style.cpu = config.cpuColor;
    style.ram = config.ramColor;
    style.vram = config.vramColor;
    style.loadLow = config.loadColorLow;
    style.loadMedium = config.loadColorMed;
    style.loadHigh = config.loadColorHigh;
    return style;
}

CustomOverlay::FontRequest FontFrom(const OverlayConfig& config) {
    CustomOverlay::FontRequest font;
    font.face = config.fontName;
    font.weight = config.fontWeight;
    font.basePixelSize = config.fontSize;
    // Made whether or not the border is on, so switching it on needs no new atlas.
    font.outlineThickness = config.textOutlineThickness;
    return font;
}

void DrawScene(CustomOverlay::Renderer& renderer, const Scene& scene, float x, float y, const SceneStyle& style) {
    renderer.DrawRoundedRectFilled(x, y, scene.width, scene.height, style.cornerRadius, style.background);
    for (const RectOp& rect : scene.rects)
        renderer.DrawRectFilled(x + rect.x, y + rect.y, rect.width, rect.height, FillColor(rect.fill, style));
    for (const TextOp& text : scene.texts) {
        // A chip's own red is the contrast; a border on it only blurs the white.
        renderer.DrawSizedText(x + text.x, y + text.y, text.text, ToneColor(text.tone, style), ToTextSize(text.size),
                               text.tone == Tone::OnChip ? 0 : style.outline);
    }
}

}  // namespace ce::overlay_panel
