// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// Bounded JSON reader for the loopback web UI; the contract is webui_json.h.
//
// Recursive descent over the caller's buffer, with every JsonLimits value enforced before the step that
// would grow: a value is counted before it is parsed, a container is refused before its children are
// parsed, and a decoded string or number literal is measured as it is appended. The input is validated as
// UTF-8 once up front, so string decoding copies multi-byte sequences verbatim and only `\u` escapes need
// their own scalar-value checks. Nothing here throws, formats or touches a locale.

#include "frontend/webui/webui_json.h"

#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace ce::frontend::webui {
namespace {

constexpr size_t kNpos = static_cast<size_t>(-1);
constexpr uint32_t kMaxCodePoint = 0x10FFFF;
constexpr uint32_t kSurrogateFirst = 0xD800;
constexpr uint32_t kSurrogateLast = 0xDFFF;

bool IsJsonSpace(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

bool IsDigit(char c) {
    return c >= '0' && c <= '9';
}

int HexDigit(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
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

// Index of the first byte that is not part of a well-formed UTF-8 sequence, or kNpos when there is none.
size_t FindInvalidUtf8(std::string_view text) {
    const size_t size = text.size();
    size_t index = 0;
    while (index < size) {
        const unsigned char lead = static_cast<unsigned char>(text[index]);
        const size_t length = Utf8LeadLength(lead);
        if (length == 1) {
            ++index;
            continue;
        }
        if (length == 0 || index + length > size) {
            return index;
        }
        uint32_t codePoint = static_cast<uint32_t>(lead & (0x7Fu >> length));
        bool wellFormed = true;
        for (size_t offset = 1; offset < length; ++offset) {
            const unsigned char next = static_cast<unsigned char>(text[index + offset]);
            if ((next & 0xC0) != 0x80) {
                wellFormed = false;
                break;
            }
            codePoint = (codePoint << 6) | (next & 0x3Fu);
        }
        if (!wellFormed) {
            return index;
        }
        // Overlong forms, UTF-16 surrogates and everything above U+10FFFF are not Unicode text.
        uint32_t minimum = 0x10000;
        if (length == 2) {
            minimum = 0x80;
        } else if (length == 3) {
            minimum = 0x800;
        }
        if (codePoint < minimum || codePoint > kMaxCodePoint) {
            return index;
        }
        if (codePoint >= kSurrogateFirst && codePoint <= kSurrogateLast) {
            return index;
        }
        index += length;
    }
    return kNpos;
}

class Parser {
public:
    Parser(std::string_view text, const JsonLimits& limits) : text_(text), limits_(limits) {}

    JsonParseResult Parse(JsonValue& out) {
        if (text_.size() > limits_.max_bytes) {
            Fail(JsonParseError::ValueLimit, limits_.max_bytes);
            return failure_;
        }
        const size_t invalid = FindInvalidUtf8(text_);
        if (invalid != kNpos) {
            Fail(JsonParseError::InvalidUtf8, invalid);
            return failure_;
        }
        out = JsonValue{};
        SkipSpace();
        if (pos_ >= text_.size()) {
            Fail(JsonParseError::Empty, pos_);
            return failure_;
        }
        if (!ParseValue(out, 1)) {
            return failure_;
        }
        SkipSpace();
        if (pos_ < text_.size()) {
            Fail(JsonParseError::TrailingGarbage, pos_);
            return failure_;
        }
        JsonParseResult result;
        result.offset = pos_;
        return result;
    }

private:
    bool Fail(JsonParseError error, size_t offset) {
        failure_.error = error;
        failure_.offset = offset;
        return false;
    }

    void SkipSpace() {
        while (pos_ < text_.size() && IsJsonSpace(text_[pos_])) {
            ++pos_;
        }
    }

    // Every value costs one unit of the budget, members' keys included.
    bool CountValue() {
        if (values_ >= limits_.max_values) {
            return Fail(JsonParseError::ValueLimit, pos_);
        }
        ++values_;
        return true;
    }

    // `depth` is one plus the number of containers enclosing this value; a container itself needs one
    // more level, which is what makes max_depth == 1 accept only a scalar document.
    bool ParseValue(JsonValue& out, size_t depth) {
        SkipSpace();
        if (pos_ >= text_.size()) {
            return Fail(JsonParseError::Truncated, pos_);
        }
        const char c = text_[pos_];
        const bool container = c == '{' || c == '[';
        if (container && depth + 1 > limits_.max_depth) {
            return Fail(JsonParseError::DepthLimit, pos_);
        }
        if (!CountValue()) {
            return false;
        }
        switch (c) {
        case '{':
            return ParseObject(out, depth + 1);
        case '[':
            return ParseArray(out, depth + 1);
        case '"':
            out.kind = JsonKind::String;
            return ParseStringBody(out.text);
        case 't':
            return ParseKeyword("true", JsonKind::Bool, true, out);
        case 'f':
            return ParseKeyword("false", JsonKind::Bool, false, out);
        case 'n':
            return ParseKeyword("null", JsonKind::Null, false, out);
        default:
            break;
        }
        if (c == '-' || IsDigit(c)) {
            return ParseNumber(out);
        }
        return Fail(JsonParseError::UnexpectedToken, pos_);
    }

    static bool HasMember(const JsonValue& object, std::string_view key) {
        for (const auto& member : object.members) {
            if (member.first.size() == key.size() && std::string_view(member.first) == key) {
                return true;
            }
        }
        return false;
    }

    bool ParseObject(JsonValue& out, size_t childDepth) {
        ++pos_;  // '{'
        out.kind = JsonKind::Object;
        SkipSpace();
        if (pos_ >= text_.size()) {
            return Fail(JsonParseError::Truncated, pos_);
        }
        if (text_[pos_] == '}') {
            ++pos_;
            return true;
        }
        for (;;) {
            SkipSpace();
            if (pos_ >= text_.size()) {
                return Fail(JsonParseError::Truncated, pos_);
            }
            if (text_[pos_] != '"') {
                return Fail(JsonParseError::UnexpectedToken, pos_);
            }
            const size_t keyOffset = pos_;
            std::string key;
            if (!CountValue()) {
                return false;
            }
            if (!ParseStringBody(key)) {
                return false;
            }
            if (HasMember(out, key)) {
                return Fail(JsonParseError::DuplicateKey, keyOffset);
            }
            SkipSpace();
            if (pos_ >= text_.size()) {
                return Fail(JsonParseError::Truncated, pos_);
            }
            if (text_[pos_] != ':') {
                return Fail(JsonParseError::UnexpectedToken, pos_);
            }
            ++pos_;
            out.members.emplace_back(std::move(key), JsonValue{});
            if (!ParseValue(out.members.back().second, childDepth)) {
                return false;
            }
            SkipSpace();
            if (pos_ >= text_.size()) {
                return Fail(JsonParseError::Truncated, pos_);
            }
            if (text_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (text_[pos_] == '}') {
                ++pos_;
                return true;
            }
            return Fail(JsonParseError::UnexpectedToken, pos_);
        }
    }

    bool ParseArray(JsonValue& out, size_t childDepth) {
        ++pos_;  // '['
        out.kind = JsonKind::Array;
        SkipSpace();
        if (pos_ >= text_.size()) {
            return Fail(JsonParseError::Truncated, pos_);
        }
        if (text_[pos_] == ']') {
            ++pos_;
            return true;
        }
        for (;;) {
            out.items.emplace_back();
            if (!ParseValue(out.items.back(), childDepth)) {
                return false;
            }
            SkipSpace();
            if (pos_ >= text_.size()) {
                return Fail(JsonParseError::Truncated, pos_);
            }
            if (text_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (text_[pos_] == ']') {
                ++pos_;
                return true;
            }
            return Fail(JsonParseError::UnexpectedToken, pos_);
        }
    }

    // `pos_` sits on the opening quote on entry.
    bool ParseStringBody(std::string& out) {
        ++pos_;
        for (;;) {
            if (pos_ >= text_.size()) {
                return Fail(JsonParseError::Truncated, pos_);
            }
            const unsigned char byte = static_cast<unsigned char>(text_[pos_]);
            if (byte == '"') {
                ++pos_;
                return true;
            }
            if (byte == '\\') {
                if (!ParseEscape(out)) {
                    return false;
                }
                continue;
            }
            if (byte < 0x20) {
                return Fail(JsonParseError::InvalidControlCharacter, pos_);
            }
            const size_t length = byte < 0x80 ? 1 : Utf8LeadLength(byte);
            if (length == 0 || pos_ + length > text_.size()) {
                // Unreachable for a document that passed the up-front UTF-8 check; kept as a guard.
                return Fail(JsonParseError::InvalidUtf8, pos_);
            }
            if (!AppendText(out, text_.substr(pos_, length), pos_)) {
                return false;
            }
            pos_ += length;
        }
    }

    bool ParseEscape(std::string& out) {
        const size_t escapeOffset = pos_;
        ++pos_;  // '\\'
        if (pos_ >= text_.size()) {
            return Fail(JsonParseError::Truncated, pos_);
        }
        const char c = text_[pos_++];
        switch (c) {
        case '"':
            return AppendText(out, "\"", escapeOffset);
        case '\\':
            return AppendText(out, "\\", escapeOffset);
        case '/':
            return AppendText(out, "/", escapeOffset);
        case 'b':
            return AppendText(out, "\b", escapeOffset);
        case 'f':
            return AppendText(out, "\f", escapeOffset);
        case 'n':
            return AppendText(out, "\n", escapeOffset);
        case 'r':
            return AppendText(out, "\r", escapeOffset);
        case 't':
            return AppendText(out, "\t", escapeOffset);
        case 'u':
            return ParseCodePointEscape(out, escapeOffset);
        default:
            return Fail(JsonParseError::InvalidEscape, escapeOffset);
        }
    }

    bool ParseCodePointEscape(std::string& out, size_t escapeOffset) {
        uint32_t codePoint = 0;
        if (!ReadHex4(codePoint)) {
            return false;
        }
        if (codePoint >= 0xD800 && codePoint <= 0xDBFF) {
            // A high surrogate only means a code point when an escaped low surrogate follows it; a raw
            // surrogate cannot appear here because the input is valid UTF-8.
            if (pos_ >= text_.size()) {
                return Fail(JsonParseError::Truncated, pos_);
            }
            if (text_[pos_] != '\\') {
                return Fail(JsonParseError::InvalidEscape, escapeOffset);
            }
            if (pos_ + 1 >= text_.size()) {
                return Fail(JsonParseError::Truncated, pos_);
            }
            if (text_[pos_ + 1] != 'u') {
                return Fail(JsonParseError::InvalidEscape, escapeOffset);
            }
            pos_ += 2;
            uint32_t low = 0;
            if (!ReadHex4(low)) {
                return false;
            }
            if (low < 0xDC00 || low > 0xDFFF) {
                return Fail(JsonParseError::InvalidEscape, escapeOffset);
            }
            codePoint = 0x10000 + ((codePoint - 0xD800) << 10) + (low - 0xDC00);
        } else if (codePoint >= 0xDC00 && codePoint <= 0xDFFF) {
            return Fail(JsonParseError::InvalidEscape, escapeOffset);
        }
        return AppendCodePoint(out, codePoint, escapeOffset);
    }

    bool ReadHex4(uint32_t& value) {
        value = 0;
        for (int i = 0; i < 4; ++i) {
            if (pos_ >= text_.size()) {
                return Fail(JsonParseError::Truncated, pos_);
            }
            const int digit = HexDigit(text_[pos_]);
            if (digit < 0) {
                return Fail(JsonParseError::InvalidEscape, pos_);
            }
            value = value * 16 + static_cast<uint32_t>(digit);
            ++pos_;
        }
        return true;
    }

    bool ParseKeyword(std::string_view keyword, JsonKind kind, bool boolean, JsonValue& out) {
        for (size_t i = 0; i < keyword.size(); ++i) {
            if (pos_ + i >= text_.size()) {
                return Fail(JsonParseError::Truncated, pos_ + i);
            }
            if (text_[pos_ + i] != keyword[i]) {
                return Fail(JsonParseError::UnexpectedToken, pos_);
            }
        }
        pos_ += keyword.size();
        out.kind = kind;
        out.boolean = boolean;
        return true;
    }

    bool ParseNumber(JsonValue& out) {
        const size_t start = pos_;
        if (text_[pos_] == '-') {
            ++pos_;
        }
        if (pos_ >= text_.size()) {
            return Fail(JsonParseError::Truncated, pos_);
        }
        if (text_[pos_] == '0') {
            ++pos_;
        } else {
            if (!IsDigit(text_[pos_])) {
                return Fail(JsonParseError::InvalidNumber, start);
            }
            while (pos_ < text_.size() && IsDigit(text_[pos_])) {
                ++pos_;
            }
        }
        if (pos_ < text_.size() && text_[pos_] == '.') {
            ++pos_;
            if (pos_ >= text_.size()) {
                return Fail(JsonParseError::Truncated, pos_);
            }
            if (!IsDigit(text_[pos_])) {
                return Fail(JsonParseError::InvalidNumber, start);
            }
            while (pos_ < text_.size() && IsDigit(text_[pos_])) {
                ++pos_;
            }
        }
        if (pos_ < text_.size() && (text_[pos_] == 'e' || text_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < text_.size() && (text_[pos_] == '+' || text_[pos_] == '-')) {
                ++pos_;
            }
            if (pos_ >= text_.size()) {
                return Fail(JsonParseError::Truncated, pos_);
            }
            if (!IsDigit(text_[pos_])) {
                return Fail(JsonParseError::InvalidNumber, start);
            }
            while (pos_ < text_.size() && IsDigit(text_[pos_])) {
                ++pos_;
            }
        }
        // `01` parses as `0` plus a second integer digit, which no JSON number may have.
        if (pos_ < text_.size() && IsDigit(text_[pos_])) {
            return Fail(JsonParseError::InvalidNumber, start);
        }
        const std::string_view literal = text_.substr(start, pos_ - start);
        if (literal.size() > limits_.max_string_bytes) {
            return Fail(JsonParseError::StringLimit, start);
        }
        double value = 0.0;
        const std::from_chars_result parsed = std::from_chars(literal.data(), literal.data() + literal.size(), value);
        // A literal outside the double range (`1e400`) has no value this reader can hand out.
        if (parsed.ec != std::errc() || parsed.ptr != literal.data() + literal.size()) {
            return Fail(JsonParseError::InvalidNumber, start);
        }
        out.kind = JsonKind::Number;
        out.number = value;
        out.text.assign(literal.data(), literal.size());
        return true;
    }

    bool AppendText(std::string& out, std::string_view bytes, size_t offset) {
        if (out.size() > limits_.max_string_bytes || bytes.size() > limits_.max_string_bytes - out.size()) {
            return Fail(JsonParseError::StringLimit, offset);
        }
        out.append(bytes.data(), bytes.size());
        return true;
    }

    bool AppendCodePoint(std::string& out, uint32_t codePoint, size_t offset) {
        char encoded[4] = {};
        size_t length = 0;
        if (codePoint < 0x80) {
            encoded[length++] = static_cast<char>(codePoint);
        } else if (codePoint < 0x800) {
            encoded[length++] = static_cast<char>(0xC0 | (codePoint >> 6));
            encoded[length++] = static_cast<char>(0x80 | (codePoint & 0x3F));
        } else if (codePoint < 0x10000) {
            encoded[length++] = static_cast<char>(0xE0 | (codePoint >> 12));
            encoded[length++] = static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F));
            encoded[length++] = static_cast<char>(0x80 | (codePoint & 0x3F));
        } else {
            encoded[length++] = static_cast<char>(0xF0 | (codePoint >> 18));
            encoded[length++] = static_cast<char>(0x80 | ((codePoint >> 12) & 0x3F));
            encoded[length++] = static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F));
            encoded[length++] = static_cast<char>(0x80 | (codePoint & 0x3F));
        }
        return AppendText(out, std::string_view(encoded, length), offset);
    }

    std::string_view text_;
    JsonLimits limits_;
    size_t pos_ = 0;
    size_t values_ = 0;
    JsonParseResult failure_;
};

}  // namespace

const JsonValue* JsonValue::Member(std::string_view key) const {
    if (kind != JsonKind::Object) {
        return nullptr;
    }
    for (const auto& member : members) {
        if (member.first.size() == key.size() && std::string_view(member.first) == key) {
            return &member.second;
        }
    }
    return nullptr;
}

bool JsonValue::GetString(std::string_view key, std::string& out) const {
    const JsonValue* member = Member(key);
    if (member == nullptr || member->kind != JsonKind::String) {
        return false;
    }
    out = member->text;
    return true;
}

bool JsonValue::GetBool(std::string_view key, bool& out) const {
    const JsonValue* member = Member(key);
    if (member == nullptr || member->kind != JsonKind::Bool) {
        return false;
    }
    out = member->boolean;
    return true;
}

bool JsonValue::GetInt(std::string_view key, int64_t& out) const {
    const JsonValue* member = Member(key);
    if (member == nullptr || member->kind != JsonKind::Number) {
        return false;
    }
    // The literal text is exact for the whole int64 range, which the double is not above 2^53.
    const char* begin = member->text.data();
    const char* end = begin + member->text.size();
    int64_t exact = 0;
    const std::from_chars_result parsed = std::from_chars(begin, end, exact);
    if (parsed.ec == std::errc() && parsed.ptr == end) {
        out = exact;
        return true;
    }
    // `1.0` and `1e3` are integers numerically, so the fallback accepts integral, in-range doubles only.
    const double value = member->number;
    constexpr double kInt64Lowest = -9223372036854775808.0;
    constexpr double kInt64Limit = 9223372036854775808.0;
    if (!(value >= kInt64Lowest && value < kInt64Limit) || std::trunc(value) != value) {
        return false;
    }
    out = static_cast<int64_t>(value);
    return true;
}

bool JsonValue::GetDouble(std::string_view key, double& out) const {
    const JsonValue* member = Member(key);
    if (member == nullptr || member->kind != JsonKind::Number) {
        return false;
    }
    out = member->number;
    return true;
}

const char* JsonParseErrorMessage(JsonParseError error) {
    switch (error) {
    case JsonParseError::None:
        return "none";
    case JsonParseError::Empty:
        return "empty document";
    case JsonParseError::Truncated:
        return "truncated document";
    case JsonParseError::UnexpectedToken:
        return "unexpected token";
    case JsonParseError::TrailingGarbage:
        return "trailing garbage";
    case JsonParseError::DepthLimit:
        return "depth limit exceeded";
    case JsonParseError::ValueLimit:
        return "value limit exceeded";
    case JsonParseError::StringLimit:
        return "string limit exceeded";
    case JsonParseError::InvalidUtf8:
        return "invalid UTF-8";
    case JsonParseError::InvalidEscape:
        return "invalid escape sequence";
    case JsonParseError::InvalidNumber:
        return "invalid number literal";
    case JsonParseError::DuplicateKey:
        return "duplicate object key";
    case JsonParseError::InvalidControlCharacter:
        return "raw control character in string";
    }
    return "unknown error";
}

JsonParseResult ParseJson(std::string_view text, JsonValue& out, const JsonLimits& limits) {
    Parser parser(text, limits);
    return parser.Parse(out);
}

bool IsValidUtf8(std::string_view text) {
    return FindInvalidUtf8(text) == kNpos;
}

}  // namespace ce::frontend::webui
