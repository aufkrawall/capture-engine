#include "glyph_outline.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace ce::glyph_outline {

namespace {

constexpr float kLargestShareOfText = 1.0f / 3.0f;

struct Reach {
    int dx;
    int dy;
    int weight;  // 0..255
};

// Every offset the border covers, with the coverage a pixel there gets from a fully covered one. Distances are between
// pixel centers, so the edge of the border runs half a pixel beyond `radius` and is blended over one pixel.
std::vector<Reach> ReachOf(float radius, int padding) {
    std::vector<Reach> reach;
    for (int dy = -padding; dy <= padding; ++dy) {
        for (int dx = -padding; dx <= padding; ++dx) {
            const float distance = std::sqrt(static_cast<float>(dx * dx + dy * dy));
            const float weight = std::clamp(radius + 1.0f - distance, 0.0f, 1.0f);
            if (weight > 0.0f)
                reach.push_back({dx, dy, static_cast<int>(std::lround(weight * 255.0f))});
        }
    }
    return reach;
}

}  // namespace

float RadiusFor(float thickness, float dpiScale, int pixelSize) {
    if (!(thickness > 0.0f) || pixelSize <= 0)
        return 0.0f;
    return (std::min)(thickness * dpiScale, static_cast<float>(pixelSize) * kLargestShareOfText);
}

int PaddingFor(float radius) {
    return radius > 0.0f ? static_cast<int>(std::ceil(radius)) : 0;
}

void Grow(const uint8_t* glyph, int width, int height, int glyphStride, float radius, uint8_t* out, int outStride,
          int channels) {
    const int padding = PaddingFor(radius);
    const std::vector<Reach> reach = ReachOf(radius, padding);
    const auto covered = [&](int x, int y) -> int {
        if (x < 0 || y < 0 || x >= width || y >= height)
            return 0;
        return glyph[(static_cast<size_t>(y) * glyphStride + x) * channels];
    };
    for (int y = 0; y < height + padding * 2; ++y) {
        for (int x = 0; x < width + padding * 2; ++x)
            out[(static_cast<size_t>(y) * outStride + x) * channels] =
                static_cast<uint8_t>(covered(x - padding, y - padding));
    }
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const int coverage = covered(x, y);
            // Only the rim of the shape reaches further than its neighbours do: a fully surrounded pixel adds nothing.
            if (coverage == 0 || (covered(x - 1, y) == 255 && covered(x + 1, y) == 255 && covered(x, y - 1) == 255 &&
                                  covered(x, y + 1) == 255))
                continue;
            for (const Reach& step : reach) {
                uint8_t& target =
                    out[(static_cast<size_t>(y + padding + step.dy) * outStride + (x + padding + step.dx)) * channels];
                target = (std::max)(target, static_cast<uint8_t>((coverage * step.weight + 127) / 255));
            }
        }
    }
}

}  // namespace ce::glyph_outline
