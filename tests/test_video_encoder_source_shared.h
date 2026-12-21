#pragma once

// Shared includes and helpers for the test_video_encoder_source suite, which is split
// across several .cpp files to stay under the AGENTS.md size ceiling.

#include <gtest/gtest.h>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <mmsystem.h>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>

#include "common/platform/raii_helpers.h"
#include "mediaengine/video/video_color_conversion_shader.h"
#include "source_fragment_reader.h"

namespace {

[[maybe_unused]] std::string ReadVideoEncoderSource() {
    const std::filesystem::path source = std::filesystem::current_path() / "mediaengine" / "video" / "video_encoder.cpp";
    return ce::test_source::ReadLogicalSource(source);
}

// Individual files in the split suite use different subsets of these helpers.
[[maybe_unused]] std::string ReadCursorRendererSource() {
    const std::filesystem::path source = std::filesystem::current_path() / "mediaengine" / "video" / "cursor_renderer.cpp";
    return ce::test_source::ReadLogicalSource(source);
}

[[maybe_unused]] std::string ReadVideoColorShaderSource() {
    const std::filesystem::path source =
        std::filesystem::current_path() / "mediaengine" / "video" / "video_color_conversion_shader.h";
    return ce::test_source::ReadLogicalSource(source);
}

[[maybe_unused]] std::string ReadVideoMetadataSource() {
    const std::filesystem::path source = std::filesystem::current_path() / "mediaengine" / "video" / "video_metadata.cpp";
    return ce::test_source::ReadLogicalSource(source);
}

[[maybe_unused]] size_t CountOccurrences(const std::string& source, const std::string& needle) {
    size_t count = 0;
    size_t position = 0;
    while ((position = source.find(needle, position)) != std::string::npos) {
        count++;
        position += needle.size();
    }
    return count;
}

struct VideoEncoderTestCopyConstants {
    uint32_t colorTransform;
    uint32_t yuvFlags;
    float outputInvWidth;
    float outputInvHeight;
    float hdrPeakNits;
    float sdrWhiteNits;
    float padding2[2];
};

[[maybe_unused]] bool CreateVideoEncoderTestD3D11Device(ce::ComGuard<ID3D11Device>& device,
                                                        ce::ComGuard<ID3D11DeviceContext>& context) {
    for (D3D_DRIVER_TYPE driver : {D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP}) {
        // NOLINTNEXTLINE(bugprone-invalid-enum-default-initialization) - output parameter written by D3D11CreateDevice
        D3D_FEATURE_LEVEL featureLevel = {};
        const HRESULT hr = D3D11CreateDevice(nullptr, driver, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                             D3D11_SDK_VERSION, device.addressof(), &featureLevel, context.addressof());
        if (SUCCEEDED(hr) && featureLevel >= D3D_FEATURE_LEVEL_11_0)
            return true;
        device.reset();
        context.reset();
    }
    return false;
}

}  // namespace
