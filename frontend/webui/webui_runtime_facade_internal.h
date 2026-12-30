// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// Internal helpers shared between webui_runtime_facade_capi.cpp and webui_runtime_facade_settings.cpp.
// Keeps each translation unit well below the file-size ceiling without exposing C ABI details to routes.

#include <cstdint>
#include <string_view>
#include <vector>

#include "frontend/webui/webui_runtime_facade.h"
#include "include/cengine/cengine.h"

namespace ce::frontend::webui::detail {

SettingsDocument DescribeSettingsCapi(ce_runtime_t* runtime);
SettingsDocument SnapshotSettingsCapi(ce_runtime_t* runtime);
SettingsDocument ParseSettingsImportCapi(ce_runtime_t* runtime, std::string_view ini);
bool ResolveSettingsPathsCapi(ce_runtime_t* runtime, SettingsPaths& out);
// Every change in `changes` (at least one) queued on one edit and committed once, against `base_revision`.
SettingsApplyResult ApplySettingsCapi(ce_runtime_t* runtime, uint64_t base_revision,
                                      const std::vector<SettingsChange>& changes);
SettingsApplyResult RemoveProfileCapi(ce_runtime_t* runtime, std::string_view name, uint64_t base_revision);
SettingsApplyResult ReplaceProfileCapi(ce_runtime_t* runtime, std::string_view old_name,
                                       const SettingsChange& replacement, uint64_t base_revision);
PreviewImage RenderOverlayPreviewCapi(ce_runtime_t* runtime, uint32_t sample, uint32_t width, uint32_t height,
                                      const std::vector<SettingEdit>& draft);
std::vector<CameraEntry> EnumerateCamerasCapi();
DeviceInventory EnumerateDevicesCapi();
std::string ReadSensorTimesCapi(ce_runtime_t* runtime);
PreviewImage RenderCameraPreviewCapi(ce_runtime_t* runtime, std::string_view device, uint32_t width, uint32_t height);

}  // namespace ce::frontend::webui::detail
