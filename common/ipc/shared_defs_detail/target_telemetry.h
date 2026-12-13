// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

#include <cctype>
#include <cstdint>
#include <cstring>

// What the hook publishes about the game it runs in, for the runtime's status (Home's "Active game", the C API's
// ce_target_info_t): the graphics API and the presented frame rate. The publication itself is
// CaptureState::injectTarget (capture_state.h); this header holds the pure parts - the API enumeration and the
// reduction of the overlay's label to it - so the hook, the runtime and the tests share one definition.
namespace ce::target_telemetry {

// The values of CE_GRAPHICS_API_* in include/cengine/cengine.h (tests/test_target_telemetry.cpp pins them).
enum class GraphicsApi : uint32_t {
    kNone = 0,
    kD3D8 = 1,
    kD3D9 = 2,
    kD3D10 = 3,
    kD3D11 = 4,
    kD3D12 = 5,
    kVulkan = 6,
    kOpenGL = 7,
    kDirectDraw = 8,
};

// A frame rate above this is not a rate but a value that has not settled; it would overflow the x1000 field.
inline constexpr double kMaxPlausibleFps = 100000.0;
// A rate older than this is a game that stopped presenting (a menu that stops the render loop, a minimized window),
// not a rate to keep reporting. The hook republishes four times a second while it presents.
inline constexpr uint32_t kRateMaxAgeMs = 2000;

namespace detail {

inline bool StartsWith(const char* text, const char* prefix) {
    return std::strncmp(text, prefix, std::strlen(prefix)) == 0;
}

// The digit run right after `prefix` is the label's API revision ("DX11.1": 11).
inline uint32_t RevisionAfter(const char* text, size_t prefixLength) {
    uint32_t revision = 0;
    for (const char* cursor = text + prefixLength; std::isdigit(static_cast<unsigned char>(*cursor)); ++cursor)
        revision = revision * 10 + static_cast<uint32_t>(*cursor - '0');
    return revision;
}

}  // namespace detail

// The API the application itself calls, from the overlay's label (hook/runtime/graphics_api_identity.h). A translated
// pipeline's label names the application's API first and the translator after the arrows ("DX11 -> DX12 (DXUP)",
// "DX9 -> Vk (DXVK)"); the application's API is what the profile and the game list are about, so the part after the
// first arrow is not read. DX6 and DX7 are Direct3D over DirectDraw and report the surface they draw on. An empty or
// unknown label is kNone: "not reported", which never replaces an earlier verdict.
inline GraphicsApi ClassifyLabel(const char* label) {
    if (!label || !*label)
        return GraphicsApi::kNone;
    if (detail::StartsWith(label, "DirectDraw") || detail::StartsWith(label, "DX6") || detail::StartsWith(label, "DX7"))
        return GraphicsApi::kDirectDraw;
    if (detail::StartsWith(label, "OpenGL"))
        return GraphicsApi::kOpenGL;
    if (detail::StartsWith(label, "Vulkan"))
        return GraphicsApi::kVulkan;
    if (detail::StartsWith(label, "DX")) {
        switch (detail::RevisionAfter(label, 2)) {
            case 8:
                return GraphicsApi::kD3D8;
            case 9:
                return GraphicsApi::kD3D9;
            case 10:
                return GraphicsApi::kD3D10;
            case 11:
                return GraphicsApi::kD3D11;
            case 12:
                return GraphicsApi::kD3D12;
            default:
                break;
        }
    }
    return GraphicsApi::kNone;
}

// One reading as the runtime gets it.
struct Snapshot {
    bool belongsToProcess = false;       // the publication names this process (tree)
    GraphicsApi graphicsApi = GraphicsApi::kNone;
    uint32_t fpsMilli = 0;               // presented frames per second x 1000; 0 = none (or too old)
};

}  // namespace ce::target_telemetry
