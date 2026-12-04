// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// Bounded JSON reader and writer for the loopback web UI (llm-wiki/webui.md).
//
// The frontend may include only frontend/**, include/cengine/** and system headers (invariant 1), so this
// is its own implementation: no third-party parser, no allocation policy a JSON decoder would not need.
// Everything a request body can drive is capped, and the caps are part of the contract, because the
// request gate admits 64 KiB bodies from a browser and the agent protocol carries 4 MiB frames.
//
// Reader: iterative descent with an explicit depth budget (`max_depth`), a total value budget
// (`max_values`), a per-string budget (`max_string_bytes`) and validated UTF-8. Duplicate object keys are
// rejected instead of letting a request mean two things. Numbers keep their literal text so a caller can
// distinguish `1` from `1.0` and refuse a value it never wrote; `number` additionally holds the double.
//
// Writer: append-only, stack-checked, and it never emits invalid output because of caller misuse - a
// missing key, a second value in the same slot, or an unbalanced End() latches `ok()` to false and the
// buffer is then discarded by the caller.
//
// Neither side throws, allocates unboundedly or assumes a locale.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ce::frontend::webui {

// Caps for one document. A caller passes tighter limits where it knows better (INI import, agent frames).
struct JsonLimits {
    size_t max_bytes = 64 * 1024;       // input length accepted at all
    size_t max_depth = 16;              // nesting of arrays/objects, 1 = a scalar document
    size_t max_values = 4096;           // values in the document, keys included
    size_t max_string_bytes = 16 * 1024;  // decoded bytes of one string, key or number literal
};

enum class JsonKind { Null, Bool, Number, String, Array, Object };

// A parsed value. `text` holds a decoded string, or the literal text of a number.
struct JsonValue {
    JsonKind kind = JsonKind::Null;
    bool boolean = false;
    double number = 0.0;
    std::string text;
    std::vector<JsonValue> items;                            // Array: elements in order
    std::vector<std::pair<std::string, JsonValue>> members;  // Object: members in order

    const JsonValue* Member(std::string_view key) const;
    // Typed accessors. They return false without touching `out` when the kind does not match.
    bool GetString(std::string_view key, std::string& out) const;
    bool GetBool(std::string_view key, bool& out) const;
    bool GetInt(std::string_view key, int64_t& out) const;
    bool GetDouble(std::string_view key, double& out) const;
    bool IsNull() const { return kind == JsonKind::Null; }
};

enum class JsonParseError {
    None,
    Empty,            // no value at all
    Truncated,        // input ended inside a value
    UnexpectedToken,  // a character that cannot start a continuation here
    TrailingGarbage,  // a complete value followed by more non-blank text
    DepthLimit,
    ValueLimit,
    StringLimit,
    InvalidUtf8,
    InvalidEscape,
    InvalidNumber,
    DuplicateKey,
    InvalidControlCharacter,  // a raw 0x00..0x1F inside a string
};

struct JsonParseResult {
    JsonParseError error = JsonParseError::None;
    size_t offset = 0;  // byte offset of the failure, for the log line
    bool ok() const { return error == JsonParseError::None; }
};

// A human-readable, stable description of `error` for logs; never NULL.
const char* JsonParseErrorMessage(JsonParseError error);

// Parses one complete document. On failure `out` is left in an unspecified but destructible state.
JsonParseResult ParseJson(std::string_view text, JsonValue& out, const JsonLimits& limits);

// Validates UTF-8 (rejecting overlong forms, surrogate code points and values above U+10FFFF).
bool IsValidUtf8(std::string_view text);

// Escapes a string for JSON output, quotes included. Invalid UTF-8 bytes become U+FFFD.
std::string EscapeJsonString(std::string_view text);

// Append-only writer. Every method is a no-op after the first misuse; `ok()` reports it.
class JsonWriter {
public:
    explicit JsonWriter(size_t reserve_bytes = 1024);

    void BeginObject();
    void EndObject();
    void BeginArray();
    void EndArray();
    // A member name; only valid directly inside an object, and it must be followed by one value.
    void Key(std::string_view key);
    void String(std::string_view value);
    // An already-formatted number. Rejected (latched) when `literal` is not a JSON number.
    void RawNumber(std::string_view literal);
    void Integer(int64_t value);
    void Unsigned(uint64_t value);
    void Double(double value);  // non-finite values are written as null
    void Bool(bool value);
    void Null();
    // Copies raw text, for a nested document this writer did not produce. It must parse as exactly one JSON
    // value, so a caller cannot smuggle a broken document past the writer's own guarantees.
    void RawJson(std::string_view json);

    bool ok() const { return ok_; }
    // True only when the document is finished: every Begin has an End. A caller must gate on this before it
    // sends `str()` anywhere, because an unclosed container is the one mistake the latch cannot see.
    bool complete() const { return ok_ && stack_.empty() && root_written_; }
    bool in_object() const { return !stack_.empty() && stack_.back().slot == Slot::Object; }
    size_t depth() const { return stack_.size(); }
    const std::string& str() const { return buffer_; }

private:
    enum class Slot { Object, Array };
    struct Frame {
        Slot slot;
        bool first;
        bool expecting_value;
    };

    void BeforeValue();
    void AfterValue();
    void Latch() { ok_ = false; }

    std::string buffer_;
    std::vector<Frame> stack_;
    bool ok_ = true;
    bool pending_key_ = false;
    bool root_written_ = false;
};

// True when `literal` is a JSON number (no leading zero, no bare '.', no bare exponent) and fits
// `max_chars`, so RawNumber never emits something a browser would refuse.
bool IsJsonNumberLiteral(std::string_view literal);

}  // namespace ce::frontend::webui
