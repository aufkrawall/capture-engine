// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The saved [Overlay] settings with a page's pending values applied, so the preview paints what a commit would
// publish. The rules are common/config/config_load_overlay.cpp's, key for key: the loader's own defaults, its bounds,
// its "auto" spellings and its palette parser. A second interpretation of a value would make a preview disagree with
// the overlay the game draws, and a page would be steered by the wrong picture.
//
// The duplication is deliberate and narrow: only the keys this renderer reads are mirrored, and
// tests/test_overlay_preview.cpp holds the answers of both paths against each other, so a change to the loader that
// this file does not follow fails there instead of quietly mispainting a page. runtime/core may include common/, so
// the number and colour parsers are the loader's own (common/platform strict parsers, config.h's token normalizer);
// only the per-key composition is repeated.

#include "runtime/core/overlay_preview.h"

#include "common/config/config.h"
#include "common/config/config_ini_reader.h"
#include "common/overlay/overlay_font_policy.h"
#include "common/overlay/overlay_position.h"
#include "common/platform/strict_float_parse.h"
#include "common/platform/strict_integer_parse.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace ce::engine {
namespace {

// What ConfigReader::GetStr answers for a stored value: the lookup has already removed a matching quote pair, and
// Trim then takes the blanks, a stray quote and a stray parenthesis off both ends (config_internal.h). A page's
// pending text never went through the file, so the same trim has to happen here.
std::string SettingText(std::string_view raw) {
    constexpr const char* kTrimmed = " \t\r\n\"()";
    const size_t begin = raw.find_first_not_of(kTrimmed);
    if (begin == std::string_view::npos)
        return std::string();
    const size_t end = raw.find_last_not_of(kTrimmed);
    return std::string(raw.substr(begin, end - begin + 1));
}

// ConfigReader::GetBool: the four spellings of each answer in any case, and the fallback for anything else.
bool BoolValue(const std::string& text, bool fallback) {
    const std::string token = NormalizeConfigToken(text);
    if (token == "true" || token == "1" || token == "yes" || token == "on")
        return true;
    if (token == "false" || token == "0" || token == "no" || token == "off")
        return false;
    return fallback;
}

// ConfigReader::GetBoundedInt: an unreadable or out of range number is the default, never a clamp.
int IntValue(const std::string& text, int fallback, int minimum, int maximum) {
    if (text.empty())
        return fallback;
    int32_t parsed = 0;
    if (!ce::TryParseInt32(text, parsed, 10) || parsed < minimum || parsed > maximum)
        return fallback;
    return static_cast<int>(parsed);
}

// ConfigReader::GetBoundedFloat, including its decimal comma.
float FloatValue(const std::string& text, float fallback, float minimum, float maximum) {
    if (text.empty())
        return fallback;
    std::string normalized = text;
    std::replace(normalized.begin(), normalized.end(), ',', '.');
    float parsed = 0.0f;
    if (!ce::TryParseFiniteFloat(normalized, parsed) || parsed < minimum || parsed > maximum)
        return fallback;
    return parsed;
}

bool IsHexDigit(unsigned char ch) {
    return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
}

// config_load.cpp's ParseColor: an RRGGBB value (a leading '#' allowed) becomes 0xAABBGGRR, which is the order the
// overlay's own colors use; anything else is the documented palette default.
uint32_t ColorValue(const std::string& text, uint32_t fallback) {
    if (text.empty())
        return fallback;
    const std::string clean = text.front() == '#' ? text.substr(1) : text;
    uint32_t rgb = 0;
    if (clean.size() != 6 || !std::all_of(clean.begin(), clean.end(), IsHexDigit) ||
        !ce::TryParseUInt32(clean, rgb, 16)) {
        return fallback;
    }
    const uint32_t red = (rgb >> 16) & 0xFFu;
    const uint32_t green = (rgb >> 8) & 0xFFu;
    const uint32_t blue = rgb & 0xFFu;
    return 0xFF000000u | (blue << 16) | (green << 8) | red;
}

// config_load_overlay.cpp's ReadAutoColor: 0 keeps the overlay's own scheme.
uint32_t AutoColorValue(const std::string& text) {
    return NormalizeConfigToken(text) == "auto" ? 0u : ColorValue(text, 0u);
}

// config_load_overlay.cpp's ParseOverlayLayout: the one place the layout name is read.
OverlayLayout LayoutValue(const std::string& text) {
    const std::string token = NormalizeConfigToken(text);
    if (token == "list")
        return OverlayLayout::List;
    if (token == "meters")
        return OverlayLayout::Meters;
    if (token == "strip")
        return OverlayLayout::Strip;
    if (token == "strip_vertical")
        return OverlayLayout::StripVertical;
    return OverlayLayout::Hero;
}

// config_load_overlay.cpp's ParseOverlayFontName: "auto" and an absent key both stay empty, which is the renderer's
// signal to walk the default face chain. GDI reads the name as a face and nothing else, so the only requirements are
// that it fits and carries no control characters.
void FontNameValue(const std::string& text, char (&fontName)[sizeof(OverlayConfig::fontName)]) {
    fontName[0] = '\0';
    const std::string token = NormalizeConfigToken(text);
    if (token.empty() || token == "auto")
        return;
    const bool printable =
        std::all_of(text.begin(), text.end(), [](unsigned char ch) { return ch >= 0x20 && ch != 0x7F; });
    if (!printable || text.size() >= sizeof(fontName))
        return;
    text.copy(fontName, text.size());
    fontName[text.size()] = '\0';
}

// config_load_overlay.cpp's ReadAutoOrBoundedInt: "auto" (or nothing) is 0, which is what makes the renderer and the
// hook pick their own weight and size.
int AutoOrBoundedIntValue(const std::string& text, int minimum, int maximum) {
    const std::string token = NormalizeConfigToken(text);
    if (token.empty() || token == "auto")
        return 0;
    int32_t parsed = 0;
    if (!ce::TryParseInt32(token, parsed, 10) || parsed < minimum || parsed > maximum)
        return 0;
    return static_cast<int>(parsed);
}

// One key's rule. `raw` is the text the commit would write, or empty when the edit removes the key - which is the
// same answer, because a removed key is one the loader reads as absent. A key outside this set changes nothing the
// preview draws and is ignored; the list is the [Overlay] surface this renderer consumes, not the whole section.
void ApplyOverlayValue(std::string_view key, std::string_view raw, OverlayConfig& out) {
    const std::string text = SettingText(raw);
    const auto is = [key](const char* name) { return ce::config_text::IniNamesEqual(key, name); };

    // Shown at all, and where.
    if (is("enabled")) {
        out.showOverlay = BoolValue(text, true);
        return;
    }
    if (is("position")) {
        // The position names are matched exactly, the way the loader matches them: a lowercase name is TopLeft.
        out.position = ce::overlay::ParseOverlayPosition(text);
        return;
    }
    if (is("padding")) {
        out.padding = IntValue(text, 10, 0, 4096);
        return;
    }
    if (is("layout")) {
        out.layout = LayoutValue(text);
        return;
    }

    // Which rows exist. The values in them come from the sample.
    if (is("show_fps")) {
        out.showFPS = BoolValue(text, true);
        return;
    }
    if (is("show_frametime")) {
        out.showFrameTime = BoolValue(text, true);
        return;
    }
    if (is("frametime_source")) {
        out.frameTimeSource = NormalizeConfigToken(text) == "presentation" ? FrameTimeSource::Presentation
                                                                               : FrameTimeSource::DisplayChange;
        return;
    }
    if (is("show_cpu")) {
        out.showCPU = BoolValue(text, true);
        return;
    }
    if (is("show_gpu")) {
        out.showGPU = BoolValue(text, true);
        return;
    }
    if (is("show_ram")) {
        out.showRAM = BoolValue(text, true);
        return;
    }
    if (is("show_vram")) {
        out.showVRAM = BoolValue(text, true);
        return;
    }
    if (is("show_recording")) {
        out.showRecording = BoolValue(text, true);
        return;
    }
    if (is("warn_not_recording")) {
        out.warnNotRecording = BoolValue(text, false);
        return;
    }
    if (is("show_fg")) {
        out.showFG = BoolValue(text, true);
        return;
    }
    if (is("show_system_latency")) {
        out.showSystemLatency = BoolValue(text, true);
        return;
    }

    // The font.
    if (is("font")) {
        FontNameValue(text, out.fontName);
        return;
    }
    if (is("font_weight")) {
        out.fontWeight = AutoOrBoundedIntValue(text, 100, 900);
        return;
    }
    if (is("scale")) {
        out.scalePercent =
            IntValue(text, ce::overlay_font::kDefaultScalePercent, ce::overlay_font::kMinScalePercent,
                     ce::overlay_font::kMaxScalePercent);
        return;
    }
    if (is("font_size")) {
        const float legacyFontSize = FloatValue(text, 0.0f, 0.0f, 512.0f);
        if (legacyFontSize > 0.0f)
            out.scalePercent = ce::overlay_font::ScalePercentFromLegacyFontSize(legacyFontSize);
        return;
    }

    // The colors, with the palette defaults the loader documents.
    if (is("bg_color")) {
        out.bgColor = ColorValue(text, 0xFF000000u);
        return;
    }
    if (is("bg_alpha")) {
        out.bgAlpha = FloatValue(text, 0.60f, 0.0f, 1.0f);
        return;
    }
    if (is("fps_color")) {
        out.fpsColor = ColorValue(text, 0xFF05FAB8u);
        return;
    }
    if (is("cpu_color")) {
        out.cpuColor = AutoColorValue(text);
        return;
    }
    if (is("gpu_color")) {
        out.gpuColor = AutoColorValue(text);
        return;
    }
    if (is("ram_color")) {
        out.ramColor = AutoColorValue(text);
        return;
    }
    if (is("vram_color")) {
        out.vramColor = AutoColorValue(text);
        return;
    }
    if (is("frametime_color")) {
        out.frametimeColor = ColorValue(text, 0xFF05FAB8u);
        return;
    }
    if (is("text_color")) {
        out.textColor = ColorValue(text, 0xFFFFFFFFu);
        return;
    }
    if (is("text_outline")) {
        out.textOutline = BoolValue(text, true);
        return;
    }
    if (is("text_outline_color")) {
        out.textOutlineColor = ColorValue(text, 0xFF000000u);
        return;
    }
    if (is("text_outline_thickness")) {
        out.textOutlineThickness = FloatValue(text, 1.5f, 0.0f, 32.0f);
        return;
    }
    if (is("rounded_corners")) {
        out.roundedCorners = FloatValue(text, 8.0f, 0.0f, 1000.0f);
        return;
    }
    if (is("load_color_low")) {
        out.loadColorLow = AutoColorValue(text);
        return;
    }
    if (is("load_color_med")) {
        out.loadColorMed = AutoColorValue(text);
        return;
    }
    if (is("load_color_high")) {
        out.loadColorHigh = AutoColorValue(text);
        return;
    }
}

}  // namespace

void ResolveOverlayPreviewConfig(const OverlayConfig& saved, const std::vector<ce::runtime::SettingsEdit>& pending,
                                 OverlayConfig& out) {
    out = saved;
    for (const ce::runtime::SettingsEdit& edit : pending) {
        // A page narrows its own edit; a section this renderer does not draw is skipped here as well.
        if (!ce::config_text::IniNamesEqual(edit.section, "Overlay"))
            continue;
        // In order, so the last value set for a key is the one previewed - and a removal resolves to the default.
        ApplyOverlayValue(edit.key, edit.value ? std::string_view(*edit.value) : std::string_view(), out);
    }
}

void ResolveSensorPreviewConfig(const HardwareSensorsConfig& saved,
                                const std::vector<ce::runtime::SettingsEdit>& pending, HardwareSensorsConfig& out) {
    out = saved;
    // Every value here is a word or a sensor's identifier; the preview only asks whether it says "off".
    const HardwareSensorsConfig defaults;
    const struct {
        const char* key;
        std::string HardwareSensorsConfig::* value;
    } keys[] = {{"enabled", &HardwareSensorsConfig::enabled},
                {"cpu_temperature", &HardwareSensorsConfig::cpuTemperature},
                {"gpu_temperature", &HardwareSensorsConfig::gpuTemperature},
                {"cpu_package_power", &HardwareSensorsConfig::cpuPackagePower},
                {"gpu_package_power", &HardwareSensorsConfig::gpuPackagePower},
                {"gpu_fan", &HardwareSensorsConfig::gpuFan},
                {"cpu_core_clock", &HardwareSensorsConfig::cpuCoreClock},
                {"gpu_core_clock", &HardwareSensorsConfig::gpuCoreClock},
                {"gpu_memory_clock", &HardwareSensorsConfig::gpuMemoryClock},
                {"gpu_voltage", &HardwareSensorsConfig::gpuVoltage},
                {"gpu_hotspot_temperature", &HardwareSensorsConfig::gpuHotspotTemperature},
                {"gpu_memory_temperature", &HardwareSensorsConfig::gpuMemoryTemperature}};
    for (const ce::runtime::SettingsEdit& edit : pending) {
        if (!ce::config_text::IniNamesEqual(edit.section, "HardwareSensors"))
            continue;
        const std::optional<std::string>& value = edit.value;
        for (const auto& entry : keys) {
            // A key taken back is its default again.
            if (ce::config_text::IniNamesEqual(edit.key, entry.key))
                out.*entry.value = value ? SettingText(*value) : defaults.*entry.value;
        }
    }
}

}  // namespace ce::engine
