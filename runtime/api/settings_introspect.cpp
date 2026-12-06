// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The API 2.3 settings introspection writers: ce_settings_describe, _snapshot, _remove_section, _parse_import,
// _get_resolved_paths. They write JSON; cengine.dll contains no JSON parser.
#include "include/cengine/cengine.h"

#include "runtime/api/capi_text.h"
#include "runtime/api/runtime_handle.h"
#include "runtime/api/settings_edit.h"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ce::capi {
namespace {

// The one buffer contract of every writer here: a NULL json only queries *needed (and answers CE_OK), a buffer
// that is too small answers CE_E_BUFFER_TOO_SMALL with *needed set, and a buffer that fits receives the document
// with its terminator. *needed counts the terminator.
ce_status_t WriteJsonDocument(const std::string& document, char* json, size_t capacity, size_t* needed) {
    const size_t required = document.size() + 1;
    if (needed)
        *needed = required;
    if (!json)
        return CE_OK;
    if (capacity < required)
        return CE_E_BUFFER_TOO_SMALL;
    std::memcpy(json, document.c_str(), required);
    return CE_OK;
}

}  // namespace
}  // namespace ce::capi

extern "C" ce_status_t ce_settings_describe(char* json, size_t capacity, size_t* needed) {
    return ce::capi::RunGuarded("ce_settings_describe", [&]() -> ce_status_t {
        std::string document;
        if (!ce::engine::DescribeSettingsSchemaJson(document))
            return CE_E_UNSUPPORTED;
        return ce::capi::WriteJsonDocument(document, json, capacity, needed);
    });
}

extern "C" ce_status_t ce_settings_snapshot(ce_runtime_t* runtime, char* json, size_t capacity, size_t* needed) {
    return ce::capi::RunGuarded("ce_settings_snapshot", [&]() -> ce_status_t {
        ce_runtime* live = ce::capi::ResolveRuntime(runtime, "ce_settings_snapshot");
        if (!live)
            return CE_E_INVALID_ARGUMENT;
        std::string document;
        if (!ce::engine::SnapshotSettingsJson(live->engine->Settings(), document))
            return CE_E_UNSUPPORTED;
        return ce::capi::WriteJsonDocument(document, json, capacity, needed);
    });
}

extern "C" ce_status_t ce_settings_remove_section(ce_settings_edit_t* edit, const char* section) {
    return ce::capi::RunGuarded("ce_settings_remove_section", [&]() -> ce_status_t {
        if (!edit || !section)
            return CE_E_INVALID_ARGUMENT;
        // The edit resolves its runtime on every use, so an edit whose runtime was destroyed is refused instead of
        // reading freed memory (ce_settings_set and ce_settings_commit do the same).
        ce_runtime* live = ce::capi::ResolveRuntime(edit->runtime, "ce_settings_remove_section");
        if (!live)
            return CE_E_INVALID_ARGUMENT;
        std::string name;
        if (ce::capi::ReadClientText(section, ce::capi::kMaxSettingNameBytes, name) != CE_OK)
            return CE_E_INVALID_ARGUMENT;
        // Every key the file stores in the section is queued for removal, and a section the file does not have is not
        // an error: it simply has nothing to remove. A multi-line list key is the one thing this cannot do. Its
        // entries are the lines after the key, so the store refuses every edit that touches one, and a queued removal
        // would leave an edit no commit can ever apply. That case refuses here, naming the key, instead of promising a
        // removal that cannot happen.
        std::vector<ce::runtime::SettingsEdit> removals;
        for (const auto& stored : live->engine->Settings().StoredValues()) {
            if (!ce::config_text::IniNamesEqual(stored.section, name))
                continue;
            if (ce::runtime::SettingsStore::IsListKey(stored.key)) {
                ConfigDiagnostic refusal;
                refusal.severity = ConfigDiagnosticSeverity::kError;
                refusal.kind = ConfigDiagnosticKind::kInvalidValue;
                refusal.section = stored.section;  // the section as the file spells it
                refusal.key = stored.key;
                refusal.message =
                    "is a multi-line list (its continuation lines are not one value); edit config.ini directly";
                edit->diagnostics = ConfigDiagnostics{};  // this call's reason, not the last commit's
                edit->diagnostics.Add(std::move(refusal));
                return CE_E_SETTINGS;
            }
            ce::runtime::SettingsEdit removal;
            removal.section = stored.section;  // the section as the file spells it
            removal.key = stored.key;
            removal.value.reset();  // a nullopt value removes the key
            removals.push_back(std::move(removal));
        }
        // The section leaves the edit entirely: what it queued for that section goes, and the removals take its place
        // (a commit applies the list in order, so a later set of one of those keys in the same edit still wins).
        std::erase_if(edit->edits, [&name](const ce::runtime::SettingsEdit& item) {
            return ce::config_text::IniNamesEqual(item.section, name);
        });
        edit->edits.insert(edit->edits.end(), removals.begin(), removals.end());
        return CE_OK;
    });
}

extern "C" ce_status_t ce_settings_parse_import(ce_runtime_t* runtime, const char* ini, size_t length, char* json,
                                                size_t capacity, size_t* needed) {
    return ce::capi::RunGuarded("ce_settings_parse_import", [&]() -> ce_status_t {
        ce_runtime* live = ce::capi::ResolveRuntime(runtime, "ce_settings_parse_import");
        if (!live)
            return CE_E_INVALID_ARGUMENT;
        if (!ini && length != 0)
            return CE_E_INVALID_ARGUMENT;
        std::string document;
        const std::string_view text = ini ? std::string_view(ini, length) : std::string_view();
        if (!ce::engine::ParseSettingsImportJson(live->engine->Settings(), text, document))
            return CE_E_UNSUPPORTED;
        return ce::capi::WriteJsonDocument(document, json, capacity, needed);
    });
}

namespace {
// At most size-1 bytes, cut back to a character boundary: a continuation byte (10xxxxxx) never starts a character.
void CopyCut(const std::string& text, char* field, size_t size) {
    size_t length = text.size() < size - 1 ? text.size() : size - 1;
    if (length < text.size()) {
        while (length > 0 && (static_cast<unsigned char>(text[length]) & 0xC0) == 0x80)
            --length;
    }
    std::memcpy(field, text.data(), length);
    field[length] = '\0';
}

// Stores one folder only when the caller's extent covers the whole field, like ce_runtime_get_status.
void StorePath(ce_resolved_paths_t* out, size_t offset, char* field, size_t size, const std::string& value) {
    if (offset + size <= out->struct_size)
        CopyCut(value, field, size);
}

}  // namespace

extern "C" ce_status_t ce_settings_get_resolved_paths(const ce_runtime_t* runtime, ce_resolved_paths_t* out) {
    return ce::capi::RunGuarded("ce_settings_get_resolved_paths", [&]() -> ce_status_t {
        ce_runtime* live = ce::capi::ResolveRuntime(runtime, "ce_settings_get_resolved_paths");
        if (!live)
            return CE_E_INVALID_ARGUMENT;
        if (!out || out->struct_size < offsetof(ce_resolved_paths_t, config_path) + sizeof(out->config_path))
            return CE_E_INVALID_ARGUMENT;
        std::vector<std::string> folders;
        if (!ce::engine::SettingsResolvedPaths(live->engine->Settings(), folders))
            return CE_E_UNSUPPORTED;
        if (folders.size() < 6)
            return CE_E_INTERNAL;
        StorePath(out, offsetof(ce_resolved_paths_t, config_path), out->config_path, sizeof(out->config_path),
                  folders[0]);
        StorePath(out, offsetof(ce_resolved_paths_t, output_dir), out->output_dir, sizeof(out->output_dir), folders[1]);
        StorePath(out, offsetof(ce_resolved_paths_t, replay_dir), out->replay_dir, sizeof(out->replay_dir), folders[2]);
        StorePath(out, offsetof(ce_resolved_paths_t, screenshot_dir), out->screenshot_dir, sizeof(out->screenshot_dir),
                  folders[3]);
        StorePath(out, offsetof(ce_resolved_paths_t, benchmark_dir), out->benchmark_dir, sizeof(out->benchmark_dir),
                  folders[4]);
        StorePath(out, offsetof(ce_resolved_paths_t, session_log_dir), out->session_log_dir,
                  sizeof(out->session_log_dir), folders[5]);
        return CE_OK;
    });
}

