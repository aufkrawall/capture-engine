// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

#include "common/ipc/shared_defs.h"

#include <cmath>
#include <cstdint>

// The hook's side of the runtime's "Active game" figures (CaptureState::injectTarget): the application's graphics API and
// the rate it presents at. One owner of the policy - what is published, how often and when a label counts as an API -
// so no routing code (D3D9/11/12, Vulkan, OpenGL, DirectDraw ...) reimplements it; they all draw through
// OverlayAdapter, which feeds this once per rendered frame.
namespace ce::target_telemetry {

class Publisher {
public:
    // How often the figures are refreshed: the runtime samples them at most every 500 ms, so a quarter second keeps them
    // fresh without a shared-memory write per frame of a 1000 fps game.
    static constexpr uint32_t kPublishIntervalMs = 250;

    // Whether OnFrame would publish at `nowTickMs`: lets the caller skip measuring the rate on the frames in between.
    bool Due(uint32_t nowTickMs) const {
        return !published_ || nowTickMs - lastPublishTickMs_ >= kPublishIntervalMs;
    }

    // One rendered frame. `apiLabel` is the overlay's label of the game's graphics API (empty while unknown), `fps` the
    // overlay's presented rate. Returns the API this call published for the first time or changed - the caller logs the
    // transition - and kNone otherwise.
    GraphicsApi OnFrame(::CaptureState& state, uint32_t pid, const char* apiLabel, double fps, uint32_t nowTickMs) {
        if (pid == 0 || !Due(nowTickMs))
            return GraphicsApi::kNone;
        published_ = true;
        lastPublishTickMs_ = nowTickMs;

        const GraphicsApi api = ClassifyLabel(apiLabel);
        const uint32_t fpsMilli = fps > 0.0 && fps <= kMaxPlausibleFps ? static_cast<uint32_t>(std::lround(fps * 1000.0)) : 0u;
        state.injectTarget.Publish(pid, api, fpsMilli, nowTickMs);

        if (api == GraphicsApi::kNone || api == lastApi_)
            return GraphicsApi::kNone;
        lastApi_ = api;
        return api;
    }

private:
    bool published_ = false;
    uint32_t lastPublishTickMs_ = 0;
    GraphicsApi lastApi_ = GraphicsApi::kNone;
};

}  // namespace ce::target_telemetry
