// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The object behind ce_settings_edit_t, shared by the entry points that build or extend one open edit
// (runtime_settings.cpp and settings_introspect.cpp). Internal to runtime/api: the client sees an opaque handle and
// owns it until a successful commit consumes it or ce_settings_discard frees it. Like every handle of the ABI it is
// used by one thread at a time.

#include "include/cengine/cengine.h"
#include "runtime/core/core.h"

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

struct ce_runtime;

struct ce_settings_edit {
    ce_runtime* runtime = nullptr;  // resolved on every use (a destroyed runtime is refused)
    uint64_t baseRevision = 0;      // the settings revision the edit was begun against
    std::vector<ce::runtime::SettingsEdit> edits;
    ConfigDiagnostics diagnostics;  // of the last commit attempt, or of a refused remove_section; a commit replaces it
};

namespace ce::capi {

// A section or key names one line of config.ini; a value is one line of text. Longer text is refused, not truncated.
inline constexpr size_t kMaxSettingNameBytes = 256;
inline constexpr size_t kMaxSettingValueBytes = 4096;

// Every pending change an open edit holds for one section, in the order it was made and as copies of the edit's own
// text. This is the one seam the settings preview reads its pending [Overlay] values through: the renderer receives
// values it owns, so it can neither hold a pointer into an edit (which a client may commit or discard while the
// preview is open) nor write to one, and it cannot see a key of a section it did not ask for. A section nothing was
// set in answers an empty list, which is not an error - the same answer as an edit that changes nothing.
std::vector<ce::runtime::SettingsEdit> PendingSectionEdits(const ce_settings_edit& edit, std::string_view section);

}  // namespace ce::capi
