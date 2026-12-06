// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/agent/discovery_epic.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>

#include "frontend/webui/webui_json.h"

namespace ce::frontend::agent {
namespace {

using ce::frontend::webui::JsonLimits;
using ce::frontend::webui::JsonParseError;
using ce::frontend::webui::JsonParseResult;
using ce::frontend::webui::JsonValue;
using ce::frontend::webui::ParseJson;

// Maps the shared reader's rejection onto the manifest vocabulary. The mapping is deliberately lossy: the discovery
// agent only needs to know that the bytes are not an Epic manifest and where the reader stopped, not which of the
// JSON productions failed. The three budget errors keep their own name because hitting a cap says the document was
// larger than a store manifest, which is worth telling apart in a log from a syntax error.
ManifestStatus MapJsonError(JsonParseError error) {
    switch (error) {
        case JsonParseError::None:
            return ManifestStatus::Ok;
        case JsonParseError::Empty:
            // Only whitespace: syntactically nothing, and certainly not a manifest.
            return ManifestStatus::NotThisManifest;
        case JsonParseError::DepthLimit:
        case JsonParseError::ValueLimit:
        case JsonParseError::StringLimit:
            return ManifestStatus::LimitExceeded;
        case JsonParseError::InvalidUtf8:
            return ManifestStatus::NotUtf8;
        case JsonParseError::Truncated:
        case JsonParseError::UnexpectedToken:
        case JsonParseError::TrailingGarbage:
        case JsonParseError::InvalidEscape:
        case JsonParseError::InvalidNumber:
        case JsonParseError::DuplicateKey:
        case JsonParseError::InvalidControlCharacter:
            return ManifestStatus::Malformed;
    }
    return ManifestStatus::Malformed;
}

// Reads a string member, leaving `out` untouched when the member is absent or is not a string. A non-string value
// where Epic writes a string is ignored rather than refused: the manifest is still usable if another field parses,
// and a renamed field must not turn into a refusal of the whole file.
void ReadStringMember(const JsonValue& object, std::string_view key, std::string& out) {
    std::string value;
    if (object.GetString(key, value)) {
        out = std::move(value);
    }
}

}  // namespace

EpicDiscovery DiscoverEpicItem(std::string_view bytes) {
    EpicDiscovery result;
    if (bytes.empty()) {
        result.outcome = ManifestOutcome{ManifestStatus::EmptyInput, 0};
        return result;
    }
    if (bytes.size() > kMaxManifestBytes) {
        result.outcome = ManifestOutcome{ManifestStatus::TooLarge, kMaxManifestBytes};
        return result;
    }

    // The reader's own caps are the manifest's caps, so a document that passes here cannot be larger than the
    // contract allows in any dimension the agent pays for. Its depth counts one level less than the other three
    // parsers here (a container at depth N needs N + 1), so the shared cap is passed with one level of slack and a
    // document with sixteen nested objects is accepted by all four or by none.
    JsonLimits limits;
    limits.max_bytes = kMaxManifestBytes;
    limits.max_depth = kMaxManifestDepth + 1;
    limits.max_values = kMaxManifestEntries;
    limits.max_string_bytes = kMaxManifestStringBytes;

    JsonValue document;
    const JsonParseResult parsed = ParseJson(bytes, document, limits);
    if (!parsed.ok()) {
        // The offset is the reader's, which is inside the input for every rejection it reports.
        result.outcome = ManifestOutcome{MapJsonError(parsed.error), parsed.offset};
        return result;
    }
    if (document.kind != webui::JsonKind::Object) {
        result.outcome = ManifestOutcome{ManifestStatus::NotThisManifest, 0};
        return result;
    }

    ReadStringMember(document, "DisplayName", result.display_name);
    if (result.display_name.empty()) {
        // The store writes both for every app it fully installed; the shorter name is the fallback for an incomplete
        // install, where DisplayName is absent but the manifest is still the record of the app.
        ReadStringMember(document, "AppName", result.display_name);
    }
    ReadStringMember(document, "InstallLocation", result.install_location);
    ReadStringMember(document, "LaunchExecutable", result.launch_executable);

    if (result.display_name.empty() && result.install_location.empty() && result.launch_executable.empty()) {
        result.outcome = ManifestOutcome{ManifestStatus::NotThisManifest, 0};
        return result;
    }
    result.outcome = ManifestOutcome{ManifestStatus::Ok, parsed.offset};
    return result;
}

}  // namespace ce::frontend::agent
