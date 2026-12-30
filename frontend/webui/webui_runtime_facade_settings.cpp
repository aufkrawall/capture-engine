// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// Settings, overlay/camera preview, and device enumeration C API adapters for CapiRuntimeFacade.
#include "frontend/webui/webui_runtime_facade_internal.h"

#include "frontend/webui/webui_ini_names.h"
#include "frontend/webui/webui_json.h"
#include "frontend/webui/webui_settings_api.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ce::frontend::webui::detail {
namespace {

bool ReadSettingsRevision(ce_runtime_t* runtime, uint64_t& out) {
    if (!runtime)
        return false;
    ce_status_info_t info{};
    info.struct_size = sizeof(info);
    if (ce_runtime_get_status(runtime, &info) != CE_OK)
        return false;
    out = info.settings_revision;
    return true;
}

template <class Writer>
bool ReadJsonDocument(Writer&& writer, std::string& out) {
    size_t needed = 0;
    if (writer(nullptr, 0, &needed) != CE_OK || needed < 2)
        return false;
    out.assign(needed, '\0');
    if (writer(out.data(), out.size(), &needed) != CE_OK)
        return false;
    out.resize(needed - 1);
    return true;
}

std::vector<SettingsDiagnostic> ReadDocumentDiagnostics(const std::string& json) {
    std::vector<SettingsDiagnostic> diagnostics;
    JsonLimits limits;
    limits.max_bytes = json.size() + 1;
    limits.max_depth = 8;
    limits.max_values = 1u << 20;
    JsonValue document;
    if (!ParseJson(json, document, limits).ok())
        return diagnostics;
    const JsonValue* entries = document.Member("diagnostics");
    if (!entries || entries->kind != JsonKind::Array)
        return diagnostics;
    for (const JsonValue& item : entries->items) {
        SettingsDiagnostic diagnostic;
        std::string severity;
        if (item.GetString("severity", severity))
            diagnostic.error = severity != "warning";
        item.GetString("key", diagnostic.key);
        item.GetString("message", diagnostic.message);
        diagnostics.push_back(std::move(diagnostic));
    }
    return diagnostics;
}

bool IsGlobalProfile(std::string_view profile) {
    return profile.empty() || profile == settings_api::kGlobalProfile;
}

SettingsDiagnostic ToSettingsDiagnostic(const ce_settings_diagnostic_t& diagnostic) {
    SettingsDiagnostic entry;
    entry.error = diagnostic.severity != CE_DIAG_WARNING;
    const std::string section = diagnostic.section ? diagnostic.section : "";
    const std::string key = diagnostic.key ? diagnostic.key : "";
    if (section.empty()) {
        entry.key = key;
    } else if (key.empty() || key == section) {
        entry.key = section;
    } else {
        entry.key = section + "." + key;
    }
    entry.message = diagnostic.message ? diagnostic.message : "";
    return entry;
}

std::vector<SettingsDiagnostic> ReadDiagnostics(ce_settings_edit_t* edit) {
    std::vector<SettingsDiagnostic> diagnostics;
    uint32_t count = 0;
    if (ce_settings_diagnostic_count(edit, &count) != CE_OK)
        return diagnostics;
    for (uint32_t index = 0; index < count; ++index) {
        ce_settings_diagnostic_t diagnostic{};
        if (ce_settings_get_diagnostic(edit, index, &diagnostic) != CE_OK)
            continue;
        diagnostics.push_back(ToSettingsDiagnostic(diagnostic));
    }
    return diagnostics;
}

bool QueueSetting(ce_settings_edit_t* edit, std::string_view profile, const SettingEdit& item, bool remove) {
    std::string section;
    std::string key;
    if (IsGlobalProfile(profile)) {
        if (!ini_names::SplitSettingAddress(item.key, section, key))
            return false;
    } else {
        section = "Profile.";
        section.append(profile);
        key = item.key;
    }
    return ce_settings_set(edit, section.c_str(), key.c_str(), remove ? nullptr : item.value.c_str()) == CE_OK;
}

ce_settings_edit_t* OpenOverlayDraft(ce_runtime_t* runtime, const std::vector<SettingEdit>& draft) {
    if (!runtime || draft.empty())
        return nullptr;
    ce_settings_edit_t* edit = nullptr;
    if (ce_settings_begin(runtime, &edit) != CE_OK || !edit)
        return nullptr;
    for (const SettingEdit& item : draft) {
        std::string section;
        std::string key;
        if (!ini_names::SplitSettingAddress(item.key, section, key) ||
            (section != "Overlay" && section != "HardwareSensors"))
            continue;
        ce_settings_set(edit, section.c_str(), key.c_str(), item.value.c_str());
    }
    return edit;
}

bool ImageFitsBuffer(const ce_image_t& image, size_t capacity) {
    if (image.width == 0 || image.height == 0)
        return false;
    if (image.stride < static_cast<size_t>(image.width) * 4)
        return false;
    const size_t rows = static_cast<size_t>(image.stride) * image.height;
    return rows <= capacity && image.needed <= capacity;
}

}  // namespace

SettingsDocument DescribeSettingsCapi(ce_runtime_t* runtime) {
    SettingsDocument document;
    if (!runtime)
        return document;
    uint64_t revision = 0;
    if (!ReadSettingsRevision(runtime, revision))
        return document;
    const auto describe = [](char* json, size_t capacity, size_t* needed) {
        return ce_settings_describe(json, capacity, needed);
    };
    if (!ReadJsonDocument(describe, document.json))
        return document;
    document.available = true;
    document.revision = revision;
    return document;
}

std::string ReadSensorTimesCapi(ce_runtime_t* runtime) {
    // One call with room to spare instead of asking for the size first: the numbers change between two calls, and with
    // them the length.
    std::string json(16 * 1024, '\0');
    size_t needed = 0;
    if (!runtime || ce_sensors_read_times(runtime, json.data(), json.size(), &needed) != CE_OK || needed == 0)
        return {};
    json.resize(needed - 1);
    return json;
}

SettingsDocument SnapshotSettingsCapi(ce_runtime_t* runtime) {
    SettingsDocument document;
    if (!runtime)
        return document;
    if (!ReadJsonDocument(
            [runtime](char* json, size_t capacity, size_t* needed) {
                return ce_settings_snapshot(runtime, json, capacity, needed);
            },
            document.json))
        return document;
    document.available = true;
    return document;
}

SettingsDocument ParseSettingsImportCapi(ce_runtime_t* runtime, std::string_view ini) {
    SettingsDocument document;
    if (!runtime)
        return document;
    const std::string text(ini);
    if (!ReadJsonDocument(
            [runtime, &text](char* json, size_t capacity, size_t* needed) {
                return ce_settings_parse_import(runtime, text.data(), text.size(), json, capacity, needed);
            },
            document.json))
        return document;
    document.available = true;
    document.diagnostics = ReadDocumentDiagnostics(document.json);
    return document;
}

bool ResolveSettingsPathsCapi(ce_runtime_t* runtime, SettingsPaths& out) {
    if (!runtime)
        return false;
    ce_resolved_paths_t paths{};
    paths.struct_size = sizeof(paths);
    if (ce_settings_get_resolved_paths(runtime, &paths) != CE_OK)
        return false;
    out.config_path = paths.config_path;
    out.output_dir = paths.output_dir;
    out.replay_dir = paths.replay_dir;
    out.screenshot_dir = paths.screenshot_dir;
    out.benchmark_dir = paths.benchmark_dir;
    out.session_log_dir = paths.session_log_dir;
    return true;
}

SettingsApplyResult ApplySettingsCapi(ce_runtime_t* runtime, uint64_t base_revision,
                                      const std::vector<SettingsChange>& changes) {
    SettingsApplyResult result;
    if (!runtime || changes.empty())
        return result;
    uint64_t revision = 0;
    if (!ReadSettingsRevision(runtime, revision)) {
        result.message = "The settings are not available right now.";
        return result;
    }
    if (revision != base_revision) {
        result.outcome = SettingsApplyOutcome::Conflict;
        result.revision = revision;
        return result;
    }
    ce_settings_edit_t* edit = nullptr;
    if (ce_settings_begin(runtime, &edit) != CE_OK || !edit) {
        result.message = "The settings are not available right now.";
        return result;
    }
    // One edit for all of them: the commit below validates and writes the whole set, or nothing of it.
    bool queued = true;
    for (const SettingsChange& change : changes) {
        for (const SettingEdit& item : change.values)
            queued = queued && QueueSetting(edit, change.profile, item, /*remove=*/false);
        for (const std::string& address : change.removed)
            queued = queued && QueueSetting(edit, change.profile, SettingEdit{address, std::string()}, /*remove=*/true);
    }
    if (!queued) {
        result.diagnostics = ReadDiagnostics(edit);
        ce_settings_discard(edit);
        if (result.diagnostics.empty()) {
            SettingsDiagnostic diagnostic;
            diagnostic.message = "The change could not be prepared.";
            result.diagnostics.push_back(std::move(diagnostic));
        }
        result.outcome = SettingsApplyOutcome::Refused;
        return result;
    }
    ce_request_t request = 0;
    const ce_status_t status = ce_settings_commit(edit, &request);
    if (status == CE_OK) {
        result.outcome = SettingsApplyOutcome::Applied;
        result.request = request;
        result.revision = base_revision;
        uint64_t published = 0;
        if (ReadSettingsRevision(runtime, published))
            result.revision = published;
        return result;
    }
    result.diagnostics = ReadDiagnostics(edit);
    ce_settings_discard(edit);
    switch (status) {
        case CE_E_SETTINGS:
            result.outcome = SettingsApplyOutcome::Refused;
            break;
        case CE_E_CONFLICT:
            result.outcome = SettingsApplyOutcome::Conflict;
            if (ReadSettingsRevision(runtime, revision))
                result.revision = revision;
            break;
        default:
            result.outcome = SettingsApplyOutcome::Unavailable;
            result.message = "The settings file could not be written.";
            break;
    }
    return result;
}

SettingsApplyResult RemoveProfileCapi(ce_runtime_t* runtime, std::string_view name, uint64_t base_revision) {
    SettingsApplyResult result;
    if (!runtime || name.empty())
        return result;
    uint64_t revision = 0;
    if (!ReadSettingsRevision(runtime, revision)) {
        result.message = "The settings are not available right now.";
        return result;
    }
    if (revision != base_revision) {
        result.outcome = SettingsApplyOutcome::Conflict;
        result.revision = revision;
        return result;
    }
    ce_settings_edit_t* edit = nullptr;
    if (ce_settings_begin(runtime, &edit) != CE_OK || !edit) {
        result.message = "The settings are not available right now.";
        return result;
    }
    const std::string section = "Profile." + std::string(name);
    const ce_status_t remove_status = ce_settings_remove_section(edit, section.c_str());
    if (remove_status != CE_OK) {
        result.diagnostics = ReadDiagnostics(edit);
        ce_settings_discard(edit);
        result.outcome = remove_status == CE_E_SETTINGS ? SettingsApplyOutcome::Refused
                                                        : SettingsApplyOutcome::Unavailable;
        if (result.diagnostics.empty())
            result.message = "That profile could not be removed.";
        return result;
    }
    ce_request_t request = 0;
    const ce_status_t status = ce_settings_commit(edit, &request);
    if (status == CE_OK) {
        result.outcome = SettingsApplyOutcome::Applied;
        result.request = request;
        result.revision = base_revision;
        uint64_t published = 0;
        if (ReadSettingsRevision(runtime, published))
            result.revision = published;
        return result;
    }
    result.diagnostics = ReadDiagnostics(edit);
    ce_settings_discard(edit);
    if (status == CE_E_SETTINGS) {
        result.outcome = SettingsApplyOutcome::Refused;
    } else if (status == CE_E_CONFLICT) {
        result.outcome = SettingsApplyOutcome::Conflict;
        if (ReadSettingsRevision(runtime, revision))
            result.revision = revision;
    } else {
        result.outcome = SettingsApplyOutcome::Unavailable;
        result.message = "The settings file could not be written.";
    }
    return result;
}

SettingsApplyResult ReplaceProfileCapi(ce_runtime_t* runtime, std::string_view old_name,
                                       const SettingsChange& replacement, uint64_t base_revision) {
    SettingsApplyResult result;
    if (!runtime || old_name.empty() || replacement.profile.empty())
        return result;
    uint64_t revision = 0;
    if (!ReadSettingsRevision(runtime, revision)) {
        result.message = "The settings are not available right now.";
        return result;
    }
    if (revision != base_revision) {
        result.outcome = SettingsApplyOutcome::Conflict;
        result.revision = revision;
        return result;
    }
    ce_settings_edit_t* edit = nullptr;
    if (ce_settings_begin(runtime, &edit) != CE_OK || !edit) {
        result.message = "The settings are not available right now.";
        return result;
    }
    const std::string old_section = "Profile." + std::string(old_name);
    const ce_status_t remove_status = ce_settings_remove_section(edit, old_section.c_str());
    if (remove_status != CE_OK) {
        result.diagnostics = ReadDiagnostics(edit);
        ce_settings_discard(edit);
        result.outcome = remove_status == CE_E_SETTINGS ? SettingsApplyOutcome::Refused
                                                        : SettingsApplyOutcome::Unavailable;
        if (result.diagnostics.empty())
            result.message = "That profile could not be renamed.";
        return result;
    }
    bool queued = true;
    for (const SettingEdit& item : replacement.values)
        queued = queued && QueueSetting(edit, replacement.profile, item, /*remove=*/false);
    if (!queued) {
        result.diagnostics = ReadDiagnostics(edit);
        ce_settings_discard(edit);
        if (result.diagnostics.empty()) {
            SettingsDiagnostic diagnostic;
            diagnostic.message = "The change could not be prepared.";
            result.diagnostics.push_back(std::move(diagnostic));
        }
        result.outcome = SettingsApplyOutcome::Refused;
        return result;
    }
    ce_request_t request = 0;
    const ce_status_t status = ce_settings_commit(edit, &request);
    if (status == CE_OK) {
        result.outcome = SettingsApplyOutcome::Applied;
        result.request = request;
        result.revision = base_revision;
        uint64_t published = 0;
        if (ReadSettingsRevision(runtime, published))
            result.revision = published;
        return result;
    }
    result.diagnostics = ReadDiagnostics(edit);
    ce_settings_discard(edit);
    if (status == CE_E_SETTINGS) {
        result.outcome = SettingsApplyOutcome::Refused;
    } else if (status == CE_E_CONFLICT) {
        result.outcome = SettingsApplyOutcome::Conflict;
        if (ReadSettingsRevision(runtime, revision))
            result.revision = revision;
    } else {
        result.outcome = SettingsApplyOutcome::Unavailable;
        result.message = "The settings file could not be written.";
    }
    return result;
}

PreviewImage RenderOverlayPreviewCapi(ce_runtime_t* runtime, uint32_t sample, uint32_t width, uint32_t height,
                                      const std::vector<SettingEdit>& draft) {
    PreviewImage image;
    if (!runtime)
        return image;
    if (sample > static_cast<uint32_t>(CE_OVERLAY_SAMPLE_IDLE)) {
        image.message = "That preview sample does not exist.";
        return image;
    }
    const int32_t code = static_cast<int32_t>(sample);
    ce_settings_edit_t* draft_edit = OpenOverlayDraft(runtime, draft);
    if (!draft.empty() && !draft_edit) {
        image.message = "The settings are not available right now.";
        return image;
    }
    ce_image_t query{};
    query.struct_size = sizeof(query);
    ce_status_t status = ce_overlay_render_preview(runtime, draft_edit, code, width, height, &query);
    if (status == CE_OK && query.needed != 0) {
        std::vector<uint8_t> pixels(query.needed, 0);
        ce_image_t filled{};
        filled.struct_size = sizeof(filled);
        filled.pixels = pixels.data();
        filled.capacity = pixels.size();
        status = ce_overlay_render_preview(runtime, draft_edit, code, width, height, &filled);
        if (status == CE_OK) {
            image.available = true;
            image.width = filled.width;
            image.height = filled.height;
            image.stride = filled.stride;
            image.pixels = std::move(pixels);
        }
    }
    if (draft_edit)
        ce_settings_discard(draft_edit);
    if (!image.available && image.message.empty()) {
        const char* text = ce_status_string(status);
        image.message = text ? text : "Overlay preview is unavailable right now.";
    }
    return image;
}

std::vector<CameraEntry> EnumerateCamerasCapi() {
    std::vector<CameraEntry> cameras;
    uint32_t count = 0;
    const uint32_t item_size = static_cast<uint32_t>(sizeof(ce_camera_info_t));
    if (ce_enumerate_cameras(nullptr, item_size, 0, &count) != CE_OK || count == 0)
        return cameras;
    std::vector<ce_camera_info_t> rows(count);
    if (ce_enumerate_cameras(rows.data(), item_size, count, &count) != CE_OK)
        return cameras;
    const size_t filled = count < rows.size() ? count : rows.size();
    cameras.reserve(filled);
    for (size_t index = 0; index < filled; ++index)
        cameras.push_back(CameraEntry{std::string(rows[index].id), std::string(rows[index].name),
                                      rows[index].is_default != 0});
    return cameras;
}

DeviceInventory EnumerateDevicesCapi() {
    DeviceInventory inv;
    // Monitors
    uint32_t count = 0;
    if (ce_enumerate_monitors(nullptr, static_cast<uint32_t>(sizeof(ce_monitor_info_t)), 0, &count) == CE_OK &&
        count > 0) {
        std::vector<ce_monitor_info_t> rows(count);
        if (ce_enumerate_monitors(rows.data(), static_cast<uint32_t>(sizeof(ce_monitor_info_t)), count, &count) ==
            CE_OK) {
            const size_t filled = count < rows.size() ? count : rows.size();
            inv.monitors.reserve(filled);
            for (size_t i = 0; i < filled; ++i) {
                inv.monitors.push_back(MonitorEntry{std::string(rows[i].id), std::string(rows[i].name),
                                                    rows[i].right - rows[i].left, rows[i].bottom - rows[i].top,
                                                    rows[i].primary != 0});
            }
        }
    }
    // Audio endpoints
    count = 0;
    if (ce_enumerate_audio_endpoints(nullptr, static_cast<uint32_t>(sizeof(ce_audio_endpoint_info_t)), 0, &count) ==
            CE_OK &&
        count > 0) {
        std::vector<ce_audio_endpoint_info_t> rows(count);
        if (ce_enumerate_audio_endpoints(rows.data(), static_cast<uint32_t>(sizeof(ce_audio_endpoint_info_t)), count,
                                         &count) == CE_OK) {
            const size_t filled = count < rows.size() ? count : rows.size();
            inv.audio.reserve(filled);
            for (size_t i = 0; i < filled; ++i) {
                inv.audio.push_back(AudioEndpointEntry{std::string(rows[i].id), std::string(rows[i].name),
                                                       rows[i].kind == CE_AUDIO_ENDPOINT_CAPTURE,
                                                       rows[i].is_default != 0});
            }
        }
    }
    // Cameras
    inv.cameras = EnumerateCamerasCapi();
    // Encoders
    count = 0;
    if (ce_enumerate_encoders(nullptr, static_cast<uint32_t>(sizeof(ce_encoder_info_t)), 0, &count) == CE_OK &&
        count > 0) {
        std::vector<ce_encoder_info_t> rows(count);
        if (ce_enumerate_encoders(rows.data(), static_cast<uint32_t>(sizeof(ce_encoder_info_t)), count, &count) ==
            CE_OK) {
            const size_t filled = count < rows.size() ? count : rows.size();
            inv.encoders.reserve(filled);
            for (size_t i = 0; i < filled; ++i) {
                const char* codec = rows[i].codec == CE_ENCODER_CODEC_HEVC  ? "hevc"
                                    : rows[i].codec == CE_ENCODER_CODEC_AV1 ? "av1"
                                                                            : "h264";
                inv.encoders.push_back(EncoderEntry{std::string(rows[i].id), std::string(rows[i].name), codec,
                                                    rows[i].hardware != 0, rows[i].available != 0});
            }
        }
    }
    return inv;
}

PreviewImage RenderCameraPreviewCapi(ce_runtime_t* runtime, std::string_view device, uint32_t width, uint32_t height) {
    PreviewImage image;
    (void)width;
    (void)height;
    if (!runtime)
        return image;
    const std::string name(device);
    ce_image_t query{};
    query.struct_size = sizeof(query);
    ce_status_t status = ce_camera_preview_frame(runtime, name.c_str(), &query);
    if (status == CE_OK) {
        if (query.needed == 0) {
            image.message = "The camera answered no picture.";
            return image;
        }
        if (query.width > kMaxCameraPreviewEdge || query.height > kMaxCameraPreviewEdge) {
            image.message = "The camera answered a frame larger than a preview can carry.";
            return image;
        }
        std::vector<uint8_t> pixels(query.needed, 0);
        ce_image_t filled{};
        filled.struct_size = sizeof(filled);
        filled.pixels = pixels.data();
        filled.capacity = pixels.size();
        status = ce_camera_preview_frame(runtime, name.c_str(), &filled);
        if (status == CE_OK) {
            if (!ImageFitsBuffer(filled, pixels.size())) {
                image.message = "The camera answered a frame that does not fit its own buffer.";
                return image;
            }
            image.available = true;
            image.width = filled.width;
            image.height = filled.height;
            image.stride = filled.stride;
            image.pixels = std::move(pixels);
            return image;
        }
    }
    switch (status) {
        case CE_E_NOT_FOUND:
            image.refusal = PreviewRefusal::UnknownDevice;
            break;
        case CE_E_BUSY:
            image.refusal = PreviewRefusal::Busy;
            break;
        case CE_E_UNSUPPORTED:
            image.refusal = PreviewRefusal::Unsupported;
            break;
        default:
            break;
    }
    if (image.message.empty()) {
        const char* text = ce_status_string(status);
        image.message = text ? text : "";
    }
    return image;
}

}  // namespace ce::frontend::webui::detail
