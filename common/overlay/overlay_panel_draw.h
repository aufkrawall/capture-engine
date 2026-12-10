#pragma once

#include "custom_overlay.h"
#include "overlay_panel.h"

#include "common/ipc/shared_defs.h"

// Puts a panel scene on the renderer: the only place tones and fills become colors.
namespace ce::overlay_panel {

class RendererMeasure final : public TextMeasure {
public:
    explicit RendererMeasure(const CustomOverlay::Renderer& renderer) : renderer_(renderer) {}
    float Width(const char* text, Size size) const override;
    FontMetrics Font(Size size) const override;

private:
    const CustomOverlay::Renderer& renderer_;
};

struct SceneStyle {
    uint32_t background = 0;
    uint32_t value = 0;
    uint32_t fps = 0;
    uint32_t outline = 0;       // 0 draws no border around the text; its width is the font atlas' (FontRequest).
    float cornerRadius = 0.0f;  // Physical pixels.
    // 0 keeps the layout's own scheme: names like the text around them, and amber for a high load only.
    uint32_t gpu = 0;
    uint32_t cpu = 0;
    uint32_t ram = 0;
    uint32_t vram = 0;
    uint32_t loadLow = 0;
    uint32_t loadMedium = 0;
    uint32_t loadHigh = 0;
};

// What the [Overlay] settings say about color, border and corners. The one reading of them: the game's overlay and the
// settings page's preview both draw with it.
SceneStyle StyleFrom(const OverlayConfig& config, float dpiScale);

// The font and the border the atlas has to be made with. `config` must outlive the request.
CustomOverlay::FontRequest FontFrom(const OverlayConfig& config);

// The background first, then the rectangles and the text, so a backend that cannot merge shapes with text
// spends one draw call on each. The caller draws the graph last.
void DrawScene(CustomOverlay::Renderer& renderer, const Scene& scene, float x, float y, const SceneStyle& style);

}  // namespace ce::overlay_panel
