// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The stable string names the web UI JSON uses for runtime enums (llm-wiki/webui.md, slice 1A).
#include "frontend/webui/webui_runtime_facade.h"

#include "include/cengine/cengine.h"

namespace ce::frontend::webui {

const char* RecordingStateName(RecordingState state) {
    switch (state) {
        case RecordingState::Idle:
            return "idle";
        case RecordingState::Starting:
            return "starting";
        case RecordingState::Live:
            return "live";
        case RecordingState::Stopping:
            return "stopping";
    }
    return "idle";
}

const char* RecordingModeName(RecordingMode mode) {
    switch (mode) {
        case RecordingMode::None:
            return "none";
        case RecordingMode::Video:
            return "video";
        case RecordingMode::ReplayBuffer:
            return "replay_buffer";
        case RecordingMode::Audio:
            return "audio";
        case RecordingMode::Stream:
            return "stream";
    }
    return "none";
}

const char* RuntimeStateName(int32_t runtime_state) {
    switch (runtime_state) {
        case CE_RUNTIME_STARTING:
            return "starting";
        case CE_RUNTIME_READY:
            return "ready";
        case CE_RUNTIME_STOPPING:
            return "stopping";
        case CE_RUNTIME_STOPPED:
            return "stopped";
        case CE_RUNTIME_FAILED:
            return "failed";
        default:
            return "starting";
    }
}

// The names the page shows are the API's own lower-case tokens; the browser maps them to friendly labels so
// the runtime never has to carry presentation text.
const char* GraphicsApiName(int32_t graphics_api) {
    switch (graphics_api) {
        case CE_GRAPHICS_API_D3D8:
            return "d3d8";
        case CE_GRAPHICS_API_D3D9:
            return "d3d9";
        case CE_GRAPHICS_API_D3D10:
            return "d3d10";
        case CE_GRAPHICS_API_D3D11:
            return "d3d11";
        case CE_GRAPHICS_API_D3D12:
            return "d3d12";
        case CE_GRAPHICS_API_VULKAN:
            return "vulkan";
        case CE_GRAPHICS_API_OPENGL:
            return "opengl";
        case CE_GRAPHICS_API_DDRAW:
            return "ddraw";
        case CE_GRAPHICS_API_NONE:
            return "none";
        default:
            return "unknown";
    }
}

const char* FrameGenerationName(int32_t fg_kind) {
    switch (fg_kind) {
        case CE_FG_DLSS:
            return "dlss";
        case CE_FG_FSR:
            return "fsr";
        case CE_FG_XEFG:
            return "xefg";
        case CE_FG_SMOOTH_MOTION:
            return "smooth_motion";
        case CE_FG_NONE:
            return "none";
        default:
            return "unknown";
    }
}

}  // namespace ce::frontend::webui
