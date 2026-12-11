#pragma once

#include <cstdint>

// The dark border behind overlay text, as coverage: the glyph's own shape grown in every direction. Baked into the
// atlas once, so an outline of any width costs a draw one extra quad per glyph.
namespace ce::glyph_outline {

// How far the border reaches in physical pixels, for one text size. `thickness` is the setting's, in pixels at 100%
// scale; a third of the text's own size is where a border starts to close letters and join their neighbours.
float RadiusFor(float thickness, float dpiScale, int pixelSize);

// The whole pixels a cell grows by on each side for that radius.
int PaddingFor(float radius);

// Writes the grown shape of a width x height coverage cell into a (width + 2p) x (height + 2p) one, p = PaddingFor.
// Strides are in texels; `channels` is the distance between two coverage bytes in both, so it works inside RGBA.
void Grow(const uint8_t* glyph, int width, int height, int glyphStride, float radius, uint8_t* out, int outStride,
          int channels);

}  // namespace ce::glyph_outline
