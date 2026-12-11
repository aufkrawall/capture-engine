// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// ce_overlay_render_preview / ce_camera_preview_frame: pixels for the settings preview (API 2.3).
#include "include/cengine/cengine.h"

#include "runtime/api/runtime_handle.h"
#include "runtime/api/settings_edit.h"

#include <cstddef>
#include <memory>
#include <vector>

namespace ce::capi {
namespace {

// An image has no partial extent: every field is both read and written, because the runtime has to know where the
// pixels are (pixels, capacity), how large the picture is (width, height) and how the rows are laid out (stride), and
// it answers all but the caller's two. A caller whose struct_size stops short of the whole struct therefore cannot
// describe an image at all, and the extent copy rule the rest of the API follows does not apply: rather than write
// fields past a short extent - and read a stale `pixels` that would become a memset of up to 64 MiB - the call is
// refused. sizeof() is the floor, so an older client with a smaller struct_size is refused loudly instead of quietly
// overrunning its own buffer.
static_assert(sizeof(ce_image_t) == 40, "kMinimumImageExtent is written for the packed x64 layout");

ce_status_t CheckImageArgument(ce_image_t* out) {
    if (!out || out->struct_size < sizeof(ce_image_t))
        return CE_E_INVALID_ARGUMENT;
    if (!out->pixels && out->capacity != 0)
        return CE_E_INVALID_ARGUMENT;
    return CE_OK;
}

}  // namespace
}  // namespace ce::capi

extern "C" ce_status_t ce_overlay_render_preview(ce_runtime_t* runtime, const ce_settings_edit_t* draft,
                                                 int32_t sample, uint32_t game_width, uint32_t game_height,
                                                 ce_image_t* out) {
    return ce::capi::RunGuarded("ce_overlay_render_preview", [&]() -> ce_status_t {
        ce_runtime* live = ce::capi::ResolveRuntime(runtime, "ce_overlay_render_preview");
        if (!live)
            return CE_E_INVALID_ARGUMENT;
        const ce_status_t checked = ce::capi::CheckImageArgument(out);
        if (checked != CE_OK)
            return checked;
        if (sample < CE_OVERLAY_SAMPLE_NORMAL || sample > CE_OVERLAY_SAMPLE_IDLE)
            return CE_E_INVALID_ARGUMENT;
        if (game_width == 0 || game_height == 0)
            return CE_E_INVALID_ARGUMENT;
        // A page previews a change before it commits it: an open edit's pending [Overlay] and [HardwareSensors] values
        // stand in for the saved ones. This file never sees the edit's storage - the accessor hands over copies - so a
        // preview cannot outlive the edit, and the edit cannot be written to by a render.
        std::vector<ce::runtime::SettingsEdit> pending;
        if (draft) {
            pending = ce::capi::PendingSectionEdits(*draft, "Overlay");
            for (ce::runtime::SettingsEdit& edit : ce::capi::PendingSectionEdits(*draft, "HardwareSensors"))
                pending.push_back(std::move(edit));
        }
        // The renderer lives in runtime/core (runtime/core/overlay_preview.h, which core.h includes): it is the only
        // place that may include common/overlay and common/config, and its own header documents the buffer contract
        // ce_image_t states.
        const std::shared_ptr<const AppConfig> settings = live->engine->Settings().Current();
        if (!settings)
            return CE_E_UNSUPPORTED;  // no settings store: there is no overlay to read, as for the JSON writers
        return ce::engine::RenderOverlayPreview({settings->overlay, settings->hardwareSensors}, pending,
                                                static_cast<ce::engine::OverlayPreviewSample>(sample), game_width,
                                                game_height, out);
    });
}

extern "C" ce_status_t ce_camera_preview_frame(ce_runtime_t* runtime, const char* device, ce_image_t* out) {
    return ce::capi::RunGuarded("ce_camera_preview_frame", [&]() -> ce_status_t {
        ce_runtime* live = ce::capi::ResolveRuntime(runtime, "ce_camera_preview_frame");
        if (!live)
            return CE_E_INVALID_ARGUMENT;
        const ce_status_t checked = ce::capi::CheckImageArgument(out);
        if (checked != CE_OK)
            return checked;
        // A camera is opened by one client at a time: the capture path owns it while a recording or the replay buffer
        // runs, and this answers CE_E_BUSY from that state once the device unit lands.
        (void)device;
        return CE_E_UNSUPPORTED;
    });
}
