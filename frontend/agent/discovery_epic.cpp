// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/agent/discovery_epic.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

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
    ReadStringMember(document, "CatalogNamespace", result.store_namespace);
    ReadStringMember(document, "CatalogItemId", result.item);
    ReadStringMember(document, "AppName", result.artifact);

    if (result.display_name.empty() && result.install_location.empty() && result.launch_executable.empty()) {
        result.outcome = ManifestOutcome{ManifestStatus::NotThisManifest, 0};
        return result;
    }
    result.outcome = ManifestOutcome{ManifestStatus::Ok, parsed.offset};
    return result;
}

EpicJournal DiscoverEpicJournal(std::string_view bytes) {
    EpicJournal result;
    if (bytes.empty()) {
        result.outcome = ManifestOutcome{ManifestStatus::EmptyInput, 0};
        return result;
    }
    if (bytes.size() > kMaxManifestBytes) {
        result.outcome = ManifestOutcome{ManifestStatus::TooLarge, kMaxManifestBytes};
        return result;
    }
    JsonLimits limits;
    limits.max_bytes = kMaxManifestBytes;
    limits.max_depth = kMaxManifestDepth + 1;
    limits.max_values = kMaxManifestEntries;
    limits.max_string_bytes = kMaxManifestStringBytes;

    // In the order each install was first written, with what its newest line says.
    std::vector<std::pair<std::string, EpicInstall>> installs;
    size_t lines = 0;
    size_t start = 0;
    while (start < bytes.size()) {
        const size_t end = bytes.find('\n', start);
        const std::string_view line =
            bytes.substr(start, end == std::string_view::npos ? std::string_view::npos : end - start);
        start = end == std::string_view::npos ? bytes.size() : end + 1;
        if (++lines > kMaxEpicJournalLines) {
            result.outcome = ManifestOutcome{ManifestStatus::LimitExceeded, start};
            return result;
        }
        JsonValue entry;
        std::string id;
        // The launcher appends while this reads, so a line that was cut off or is no object is left out on its own.
        if (!ParseJson(line, entry, limits).ok() || entry.kind != webui::JsonKind::Object ||
            !entry.GetString("installationId", id) || id.empty())
            continue;
        const auto known = std::find_if(installs.begin(), installs.end(),
                                        [&id](const auto& install) { return install.first == id; });
        EpicInstall install;
        ReadStringMember(entry, "dir", install.folder);
        // The last line of an install that was removed names it and nothing else ("deleted": true).
        if (install.folder.empty()) {
            if (known != installs.end())
                installs.erase(known);
            continue;
        }
        ReadStringMember(entry, "launchExecutable", install.launch_executable);
        ReadStringMember(entry, "namespace", install.store_namespace);
        ReadStringMember(entry, "itemId", install.item);
        ReadStringMember(entry, "artifactId", install.artifact);
        if (known != installs.end())
            known->second = std::move(install);
        else
            installs.emplace_back(std::move(id), std::move(install));
    }
    for (auto& install : installs)
        result.installs.push_back(std::move(install.second));
    result.outcome = ManifestOutcome{ManifestStatus::Ok, bytes.size()};
    return result;
}

}  // namespace ce::frontend::agent
