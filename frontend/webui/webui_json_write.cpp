// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// JSON writer and string escaper for the loopback web UI; the contract is webui_json.h.
//
// The writer is append-only and frame-checked: every value asks BeforeValue() for the slot it is about to
// fill and reports completion through AfterValue(), so a key outside an object, a second value in one slot,
// an unbalanced End() or a second root value latches ok() to false instead of appending output a browser
// would refuse. String() and RawNumber() validate their input before any frame state moves, so a latched
// writer has only ever appended bytes for requests that were well formed. The caller discards `str()` when
// ok() is false. Nothing here throws, formats with a locale or reads one.

#include "frontend/webui/webui_json.h"

#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <system_error>

namespace ce::frontend::webui {
namespace {

constexpr char kHexDigits[] = "0123456789abcdef";

bool IsDigit(char c) {
    return c >= '0' && c <= '9';
}

// Byte length of the sequence a UTF-8 lead byte introduces, or 0 when the byte cannot start one.
size_t Utf8LeadLength(unsigned char lead) {
    if (lead < 0x80) {
        return 1;
    }
    if ((lead & 0xE0) == 0xC0) {
        return 2;
    }
    if ((lead & 0xF0) == 0xE0) {
        return 3;
    }
    if ((lead & 0xF8) == 0xF0) {
        return 4;
    }
    return 0;
}

}  // namespace

bool IsJsonNumberLiteral(std::string_view literal) {
    const size_t size = literal.size();
    size_t index = 0;
    if (index < size && literal[index] == '-') {
        ++index;
    }
    if (index >= size) {
        return false;
    }
    if (literal[index] == '0') {
        ++index;
    } else if (literal[index] >= '1' && literal[index] <= '9') {
        ++index;
        while (index < size && IsDigit(literal[index])) {
            ++index;
        }
    } else {
        return false;
    }
    if (index < size && literal[index] == '.') {
        ++index;
        const size_t digitsStart = index;
        while (index < size && IsDigit(literal[index])) {
            ++index;
        }
        if (index == digitsStart) {
            return false;
        }
    }
    if (index < size && (literal[index] == 'e' || literal[index] == 'E')) {
        ++index;
        if (index < size && (literal[index] == '+' || literal[index] == '-')) {
            ++index;
        }
        const size_t digitsStart = index;
        while (index < size && IsDigit(literal[index])) {
            ++index;
        }
        if (index == digitsStart) {
            return false;
        }
    }
    return index == size;
}

std::string EscapeJsonString(std::string_view text) {
    std::string escaped;
    escaped.reserve(text.size() + 2);
    escaped.push_back('"');
    const size_t size = text.size();
    size_t index = 0;
    while (index < size) {
        const unsigned char byte = static_cast<unsigned char>(text[index]);
        switch (byte) {
        case '"':
            escaped += "\\\"";
            ++index;
            continue;
        case '\\':
            escaped += "\\\\";
            ++index;
            continue;
        case '\b':
            escaped += "\\b";
            ++index;
            continue;
        case '\f':
            escaped += "\\f";
            ++index;
            continue;
        case '\n':
            escaped += "\\n";
            ++index;
            continue;
        case '\r':
            escaped += "\\r";
            ++index;
            continue;
        case '\t':
            escaped += "\\t";
            ++index;
            continue;
        default:
            break;
        }
        if (byte < 0x20) {
            escaped += "\\u00";
            escaped.push_back(kHexDigits[byte >> 4]);
            escaped.push_back(kHexDigits[byte & 0x0F]);
            ++index;
            continue;
        }
        if (byte < 0x80) {
            escaped.push_back(static_cast<char>(byte));
            ++index;
            continue;
        }
        // Valid sequences are copied byte for byte; every byte without a well-formed sequence becomes U+FFFD.
        const size_t length = Utf8LeadLength(byte);
        if (length != 0 && index + length <= size && IsValidUtf8(text.substr(index, length))) {
            escaped.append(text.data() + index, length);
            index += length;
            continue;
        }
        escaped += "\xEF\xBF\xBD";
        ++index;
    }
    escaped.push_back('"');
    return escaped;
}

JsonWriter::JsonWriter(size_t reserve_bytes) {
    buffer_.reserve(reserve_bytes);
}

void JsonWriter::BeforeValue() {
    if (!ok_) {
        return;
    }
    if (stack_.empty()) {
        if (root_written_) {
            Latch();
        }
        return;
    }
    Frame& frame = stack_.back();
    if (frame.slot == Slot::Object) {
        if (!pending_key_) {
            Latch();
            return;
        }
        pending_key_ = false;
        frame.expecting_value = false;
        return;
    }
    if (!frame.first) {
        buffer_.push_back(',');
    }
    frame.first = false;
}

void JsonWriter::AfterValue() {
    if (stack_.empty()) {
        root_written_ = true;
    }
}

void JsonWriter::BeginObject() {
    if (!ok_) {
        return;
    }
    BeforeValue();
    if (!ok_) {
        return;
    }
    buffer_.push_back('{');
    stack_.push_back(Frame{Slot::Object, true, false});
}

void JsonWriter::EndObject() {
    if (!ok_) {
        return;
    }
    if (stack_.empty() || stack_.back().slot != Slot::Object) {
        Latch();
        return;
    }
    if (stack_.back().expecting_value || pending_key_) {
        Latch();
        return;
    }
    buffer_.push_back('}');
    stack_.pop_back();
    AfterValue();
}

void JsonWriter::BeginArray() {
    if (!ok_) {
        return;
    }
    BeforeValue();
    if (!ok_) {
        return;
    }
    buffer_.push_back('[');
    stack_.push_back(Frame{Slot::Array, true, false});
}

void JsonWriter::EndArray() {
    if (!ok_) {
        return;
    }
    if (stack_.empty() || stack_.back().slot != Slot::Array) {
        Latch();
        return;
    }
    if (stack_.back().expecting_value || pending_key_) {
        Latch();
        return;
    }
    buffer_.push_back(']');
    stack_.pop_back();
    AfterValue();
}

void JsonWriter::Key(std::string_view key) {
    if (!ok_) {
        return;
    }
    if (stack_.empty() || stack_.back().slot != Slot::Object) {
        Latch();
        return;
    }
    if (pending_key_) {
        Latch();
        return;
    }
    Frame& frame = stack_.back();
    if (!frame.first) {
        buffer_.push_back(',');
    }
    frame.first = false;
    // `pending_key_` and the frame flag always move together; the flat flag keeps the value-side checks
    // free of frame lookups.
    pending_key_ = true;
    frame.expecting_value = true;
    buffer_ += EscapeJsonString(key);
    buffer_.push_back(':');
}

void JsonWriter::String(std::string_view value) {
    if (!ok_) {
        return;
    }
    BeforeValue();
    if (!ok_) {
        return;
    }
    buffer_ += EscapeJsonString(value);
    AfterValue();
}

void JsonWriter::RawNumber(std::string_view literal) {
    if (!ok_) {
        return;
    }
    if (!IsJsonNumberLiteral(literal)) {
        Latch();
        return;
    }
    BeforeValue();
    if (!ok_) {
        return;
    }
    buffer_.append(literal.data(), literal.size());
    AfterValue();
}

void JsonWriter::Integer(int64_t value) {
    if (!ok_) {
        return;
    }
    char digits[24] = {};
    const std::to_chars_result formatted = std::to_chars(digits, digits + sizeof(digits), value);
    if (formatted.ec != std::errc()) {
        Latch();
        return;
    }
    const std::string_view literal(digits, static_cast<size_t>(formatted.ptr - digits));
    BeforeValue();
    if (!ok_) {
        return;
    }
    buffer_.append(literal.data(), literal.size());
    AfterValue();
}

void JsonWriter::Unsigned(uint64_t value) {
    if (!ok_) {
        return;
    }
    char digits[24] = {};
    const std::to_chars_result formatted = std::to_chars(digits, digits + sizeof(digits), value);
    if (formatted.ec != std::errc()) {
        Latch();
        return;
    }
    const std::string_view literal(digits, static_cast<size_t>(formatted.ptr - digits));
    BeforeValue();
    if (!ok_) {
        return;
    }
    buffer_.append(literal.data(), literal.size());
    AfterValue();
}

void JsonWriter::Double(double value) {
    if (!ok_) {
        return;
    }
    if (!std::isfinite(value)) {
        BeforeValue();
        if (!ok_) {
            return;
        }
        buffer_ += "null";
        AfterValue();
        return;
    }
    char digits[64] = {};
    const std::to_chars_result formatted = std::to_chars(digits, digits + sizeof(digits), value);
    if (formatted.ec != std::errc()) {
        Latch();
        return;
    }
    const std::string_view literal(digits, static_cast<size_t>(formatted.ptr - digits));
    if (!IsJsonNumberLiteral(literal)) {
        Latch();
        return;
    }
    BeforeValue();
    if (!ok_) {
        return;
    }
    buffer_.append(literal.data(), literal.size());
    AfterValue();
}

void JsonWriter::Bool(bool value) {
    if (!ok_) {
        return;
    }
    BeforeValue();
    if (!ok_) {
        return;
    }
    buffer_ += (value ? "true" : "false");
    AfterValue();
}

void JsonWriter::Null() {
    if (!ok_) {
        return;
    }
    BeforeValue();
    if (!ok_) {
        return;
    }
    buffer_ += "null";
    AfterValue();
}

void JsonWriter::RawJson(std::string_view json) {
    if (!ok_)
        return;
    // Verbatim is not the same as unchecked: the text has to be one complete JSON value, or the document this
    // writer promised would be unreadable by the reader on the other side. Size and value budgets follow the
    // trusted buffer the caller already holds in memory (the full ce_settings_describe schema exceeds the
    // default 64 KiB / 4096-value request caps), while depth, UTF-8 and syntax remain enforced.
    JsonLimits limits;
    if (json.size() > limits.max_bytes)
        limits.max_bytes = json.size();
    if (json.size() > limits.max_values)
        limits.max_values = json.size();
    if (json.size() > limits.max_string_bytes)
        limits.max_string_bytes = json.size();
    JsonValue parsed;
    if (!ParseJson(json, parsed, limits).ok()) {
        Latch();
        return;
    }
    BeforeValue();
    buffer_.append(json);
    AfterValue();
}

}  // namespace ce::frontend::webui
