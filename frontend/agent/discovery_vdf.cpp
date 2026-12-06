// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/agent/discovery_vdf.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "frontend/webui/webui_json.h"

namespace ce::frontend::agent {
namespace {

using ce::frontend::webui::IsValidUtf8;

// One key of the tree. Steam writes either a scalar entry (`"name" "value"`) or a body (`"apps" { ... }`), never
// both, so a node without a body carries the scalar value and a node with a body carries none.
struct VdfEntry {
    std::string key;
    std::string value;
    std::vector<VdfEntry> body;
};

char ToLowerAscii(char character) {
    if (character >= 'A' && character <= 'Z') {
        return static_cast<char>(character - 'A' + 'a');
    }
    return character;
}

// Steam's own files disagree on the case of their root and field names between client versions ("LibraryFolders"
// and "libraryfolders", "AppState" and "appstate"), so every name this unit looks for is compared without case.
bool EqualsIgnoreCaseAscii(std::string_view left, std::string_view right) {
    if (left.size() != right.size()) {
        return false;
    }
    for (size_t index = 0; index < left.size(); ++index) {
        if (ToLowerAscii(left[index]) != ToLowerAscii(right[index])) {
            return false;
        }
    }
    return true;
}

// Recursive descent over one KeyValues document. The parser holds no state between calls and never touches anything
// but the caller's buffer, so two parses cannot influence each other and there is nothing for a fuzz run to reset.
class VdfParser {
public:
    explicit VdfParser(std::string_view text) : text_(text) {}

    ManifestOutcome Parse(std::vector<VdfEntry>& roots) {
        std::vector<VdfEntry> parsed;
        ParseList(parsed, 0);
        if (failed()) {
            return ManifestOutcome{status_, error_offset_};
        }
        roots = std::move(parsed);
        return ManifestOutcome{ManifestStatus::Ok, pos_};
    }

private:
    void Fail(ManifestStatus status) {
        if (status_ == ManifestStatus::Ok) {
            status_ = status;
            error_offset_ = at_end() ? text_.size() : pos_;
        }
    }

    bool failed() const { return status_ != ManifestStatus::Ok; }
    bool at_end() const { return pos_ >= text_.size(); }

    // Skips the whitespace and the `//` comments Steam puts between entries. KeyValues has no block comments, so
    // `/*` stays an ordinary byte here and is refused by the key parser instead of silently swallowing a document.
    void SkipBlank() {
        while (!at_end()) {
            const char character = text_[pos_];
            if (character == ' ' || character == '\t' || character == '\r' || character == '\n' || character == '\v' ||
                character == '\f') {
                ++pos_;
                continue;
            }
            if (character == '/' && pos_ + 1 < text_.size() && text_[pos_ + 1] == '/') {
                pos_ += 2;
                while (!at_end() && text_[pos_] != '\n') {
                    ++pos_;
                }
                continue;
            }
            return;
        }
    }

    // A quoted key or value. The cap applies to the decoded bytes, so escaping cannot be used to grow a string past
    // it either; the length of the raw run is bounded by the input cap that the entry point already checked.
    bool ParseQuoted(std::string& out) {
        if (at_end() || text_[pos_] != '"') {
            Fail(ManifestStatus::Malformed);
            return false;
        }
        ++pos_;
        out.clear();
        while (true) {
            if (at_end()) {
                Fail(ManifestStatus::Malformed);  // the string was never closed
                return false;
            }
            const char character = text_[pos_++];
            if (character == '"') {
                return true;
            }
            if (character == '\\') {
                if (at_end()) {
                    Fail(ManifestStatus::Malformed);  // an escape with nothing left to escape
                    return false;
                }
                const char escaped = text_[pos_++];
                switch (escaped) {
                    case 'n':
                        out.push_back('\n');
                        break;
                    case 'r':
                        out.push_back('\r');
                        break;
                    case 't':
                        out.push_back('\t');
                        break;
                    default:
                        // Everything else, the doubled separator of a Windows path included, is the byte itself.
                        out.push_back(escaped);
                        break;
                }
            } else {
                out.push_back(character);
            }
            if (out.size() > kMaxManifestStringBytes) {
                Fail(ManifestStatus::LimitExceeded);
                return false;
            }
        }
    }

    // Parses a key/value list up to its closing brace, or to the end of the input at depth 0. A body that is still
    // open when the input ends is malformed rather than truncated-but-usable: Steam writes these files in one go.
    void ParseList(std::vector<VdfEntry>& out, size_t depth) {
        if (depth > kMaxManifestDepth) {
            Fail(ManifestStatus::LimitExceeded);
            return;
        }
        while (!failed()) {
            SkipBlank();
            if (at_end()) {
                if (depth != 0) {
                    Fail(ManifestStatus::Malformed);  // a body that was never closed
                }
                return;
            }
            if (text_[pos_] == '}') {
                if (depth == 0) {
                    Fail(ManifestStatus::Malformed);  // a brace with nothing to close
                    return;
                }
                ++pos_;
                return;
            }
            VdfEntry entry;
            if (!ParseQuoted(entry.key)) {
                return;
            }
            if (++entries_ > kMaxManifestEntries) {
                Fail(ManifestStatus::LimitExceeded);
                return;
            }
            SkipBlank();
            if (at_end()) {
                Fail(ManifestStatus::Malformed);  // a key with neither a value nor a body
                return;
            }
            if (text_[pos_] == '{') {
                ++pos_;
                ParseList(entry.body, depth + 1);
                if (failed()) {
                    return;
                }
            } else if (!ParseQuoted(entry.value)) {
                return;
            }
            out.push_back(std::move(entry));
        }
    }

    std::string_view text_;
    size_t pos_ = 0;
    size_t entries_ = 0;
    ManifestStatus status_ = ManifestStatus::Ok;
    size_t error_offset_ = 0;
};

// The root entry with that name and a body, or NULL. A root without a body is not a document Steam wrote.
//
// A repeated key is kept by the parser and both lookups here (this one and FindField below) take the first in document
// order. That is intended, not an oversight: KeyValues is a list of pairs and states no uniqueness rule, and the agent
// reads files the launcher still opens, so refusing a repeat would invent a rule and reject a manifest Steam accepts.
// It is also the rule discovery_battlenet.cpp documents for the same kind of input ("a later duplicate of a name is
// not a second value"), while the XML reader refuses a repeated attribute and the JSON reader a repeated object key
// because those grammars do define a name as unique. Nothing is lost by the difference: first-in-document-order is
// deterministic, so no lookup can be ambiguous, and whoever can write the file could put that value in the one place
// anyway.
const VdfEntry* FindRoot(const std::vector<VdfEntry>& roots, std::string_view name) {
    for (const VdfEntry& entry : roots) {
        if (EqualsIgnoreCaseAscii(entry.key, name) && !entry.body.empty()) {
            return &entry;
        }
    }
    return nullptr;
}

// The scalar value of that field inside `entry`, or NULL. A field written as a body is not a scalar and is skipped.
const VdfEntry* FindField(const VdfEntry& entry, std::string_view name) {
    for (const VdfEntry& field : entry.body) {
        if (!field.body.empty()) {
            continue;
        }
        if (EqualsIgnoreCaseAscii(field.key, name)) {
            return &field;
        }
    }
    return nullptr;
}

// A Steam app id as Steam writes it: decimal digits, no sign, no padding. Zero is not an app id, so it is refused
// along with everything that does not fit the field.
bool ParseAppId(std::string_view text, uint32_t& out) {
    if (text.empty() || text.size() > 10) {
        return false;
    }
    uint64_t value = 0;
    for (const char character : text) {
        if (character < '0' || character > '9') {
            return false;
        }
        value = value * 10 + static_cast<uint64_t>(character - '0');
    }
    if (value == 0 || value > 0xFFFFFFFFull) {
        return false;
    }
    out = static_cast<uint32_t>(value);
    return true;
}

}  // namespace

SteamDiscovery DiscoverSteamVdf(std::string_view bytes) {
    SteamDiscovery result;
    if (bytes.empty()) {
        result.outcome = ManifestOutcome{ManifestStatus::EmptyInput, 0};
        return result;
    }
    if (bytes.size() > kMaxManifestBytes) {
        result.outcome = ManifestOutcome{ManifestStatus::TooLarge, kMaxManifestBytes};
        return result;
    }
    // A VDF Steam wrote is UTF-8, and a library path with a non-ASCII character is the reason this check is here
    // rather than a byte-range restriction: the agent hands these strings on as UTF-8.
    if (!IsValidUtf8(bytes)) {
        result.outcome = ManifestOutcome{ManifestStatus::NotUtf8, 0};
        return result;
    }

    std::vector<VdfEntry> roots;
    VdfParser parser(bytes);
    result.outcome = parser.Parse(roots);
    if (!result.outcome.ok()) {
        return result;
    }

    if (const VdfEntry* libraries = FindRoot(roots, "libraryfolders"); libraries != nullptr) {
        for (const VdfEntry& library : libraries->body) {
            const VdfEntry* path = FindField(library, "path");
            if (path != nullptr && !path->value.empty()) {
                result.library_paths.push_back(path->value);
            }
        }
        if (result.library_paths.empty()) {
            result.outcome = ManifestOutcome{ManifestStatus::NotThisManifest, 0};
            return result;
        }
        result.kind = SteamManifestKind::LibraryFolders;
        return result;
    }

    if (const VdfEntry* state = FindRoot(roots, "AppState"); state != nullptr) {
        uint32_t app_id = 0;
        const VdfEntry* id = FindField(*state, "appid");
        if (id == nullptr || !ParseAppId(id->value, app_id)) {
            // Without the id the manifest cannot be placed in a library, so it is not usable as one.
            result.outcome = ManifestOutcome{ManifestStatus::NotThisManifest, 0};
            return result;
        }
        SteamApp app;
        app.app_id = app_id;
        if (const VdfEntry* name = FindField(*state, "name"); name != nullptr) {
            app.name = name->value;
        }
        if (const VdfEntry* install_dir = FindField(*state, "installdir"); install_dir != nullptr) {
            app.install_dir = install_dir->value;
        }
        result.apps.push_back(std::move(app));
        result.kind = SteamManifestKind::AppManifest;
        return result;
    }

    result.outcome = ManifestOutcome{ManifestStatus::NotThisManifest, 0};
    return result;
}

}  // namespace ce::frontend::agent
