// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The schema's area builders. Each owns one part of config.ini so no file grows past the 800-line ceiling, and so
// a change to one area never conflicts with another. config_schema.cpp concatenates them.
//
// Every builder returns entries whose text is static (string literals or config_defaults.h constants); the
// registry keeps the merged vector.

#include "common/config/config_schema.h"

#include <vector>

namespace ce::config::detail {

std::vector<SchemaEntry> BuildCaptureSchema();    // [General] capture, [Video], monitors, encoders
std::vector<SchemaEntry> BuildOutputSchema();     // output, replay, screenshots, benchmarks, streaming, paths
std::vector<SchemaEntry> BuildOverlaySchema();    // [Overlay], [DesktopOverlay], sensors, face camera
std::vector<SchemaEntry> BuildTweaksSchema();     // [Enhancements], UE5, third-party tools, [UI], startup
std::vector<SchemaEntry> BuildAudioSchema();      // the audio sources and the [Profile.*] overrides
std::vector<SchemaEntry> BuildAppSchema();        // [Logging], [Diagnostics], [Performance], [AudioSync], lists

// Sorts and validates the merged set: duplicate (section, key), an enum without values, a bound that is not a
// number, a depends_on that names an unknown key. A violation is a programming error, not a user error: it is
// reported through an assertion in debug builds, and by the data direction in tests/test_config_schema_data.cpp
// (an enum without values, a bound that is not a number) together with the coverage direction in
// tests/test_config_schema_completeness.cpp.
std::vector<SchemaEntry> MergeAndSort(std::vector<SchemaEntry> entries);

}  // namespace ce::config::detail
