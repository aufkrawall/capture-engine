// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

#pragma once

#include "common/ipc/shared_defs_detail/abi_constants_and_config.h"

#include <algorithm>
#include <cmath>
#include <string_view>

namespace ce::overlay {

struct PanelOrigin {
    float x = 0.0f;
    float y = 0.0f;
};

// Exact case-sensitive spelling, matching config.ini and the settings schema. Unknown or differently cased
// tokens fall back to TopLeft.
inline OverlayPosition ParseOverlayPosition(std::string_view value) {
    if (value == "TopCenter")
        return OverlayPosition::TopCenter;
    if (value == "TopRight")
        return OverlayPosition::TopRight;
    if (value == "LeftCenter")
        return OverlayPosition::LeftCenter;
    if (value == "RightCenter")
        return OverlayPosition::RightCenter;
    if (value == "BottomLeft")
        return OverlayPosition::BottomLeft;
    if (value == "BottomCenter")
        return OverlayPosition::BottomCenter;
    if (value == "BottomRight")
        return OverlayPosition::BottomRight;
    return OverlayPosition::TopLeft;
}

// One positioning policy shared by the in-game hook renderer and the Web UI preview renderer.
// Corner and edge-pinned axes keep `padding` from that edge; centered axes are pixel-snapped to the
// middle of the viewport and clamped at 0 when the panel is wider/taller than the viewport.
inline PanelOrigin ResolveOverlayOrigin(OverlayPosition position, float viewportWidth, float viewportHeight,
                                        float panelWidth, float panelHeight, float padding) {
    PanelOrigin origin{padding, padding};
    switch (position) {
        case OverlayPosition::TopLeft:
            break;
        case OverlayPosition::TopCenter:
            origin.x = (std::max)(0.0f, std::round((viewportWidth - panelWidth) * 0.5f));
            break;
        case OverlayPosition::TopRight:
            origin.x = (std::max)(0.0f, viewportWidth - padding - panelWidth);
            break;
        case OverlayPosition::LeftCenter:
            origin.y = (std::max)(0.0f, std::round((viewportHeight - panelHeight) * 0.5f));
            break;
        case OverlayPosition::RightCenter:
            origin.x = (std::max)(0.0f, viewportWidth - padding - panelWidth);
            origin.y = (std::max)(0.0f, std::round((viewportHeight - panelHeight) * 0.5f));
            break;
        case OverlayPosition::BottomLeft:
            origin.y = (std::max)(0.0f, viewportHeight - padding - panelHeight);
            break;
        case OverlayPosition::BottomCenter:
            origin.x = (std::max)(0.0f, std::round((viewportWidth - panelWidth) * 0.5f));
            origin.y = (std::max)(0.0f, viewportHeight - padding - panelHeight);
            break;
        case OverlayPosition::BottomRight:
            origin.x = (std::max)(0.0f, viewportWidth - padding - panelWidth);
            origin.y = (std::max)(0.0f, viewportHeight - padding - panelHeight);
            break;
    }
    return origin;
}

}  // namespace ce::overlay
