// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The one JSON string writer of the settings documents (common/config/config_json.h).
#include "common/config/config_json.h"

#include <cstddef>

#include "common/config/config_text_encoding.h"

namespace ce::config {
namespace {

constexpr char kHexDigits[] = "0123456789abcdef";

// The length a UTF-8 lead byte announces, or 0 for a byte that cannot start a sequence.
size_t Utf8LeadLength(unsigned char lead) {
    if (lead >= 0xC2 && lead <= 0xDF)
        return 2;
    if (lead >= 0xE0 && lead <= 0xEF)
        return 3;
    if (lead >= 0xF0 && lead <= 0xF4)
        return 4;
    return 0;
}

}  // namespace

void AppendJsonString(std::string& out, std::string_view text) {
    out.push_back('"');
    size_t index = 0;
    while (index < text.size()) {
        const unsigned char byte = static_cast<unsigned char>(text[index]);
        switch (byte) {
            case '"':
                out += "\\\"";
                ++index;
                continue;
            case '\\':
                out += "\\\\";
                ++index;
                continue;
            case '\b':
                out += "\\b";
                ++index;
                continue;
            case '\f':
                out += "\\f";
                ++index;
                continue;
            case '\n':
                out += "\\n";
                ++index;
                continue;
            case '\r':
                out += "\\r";
                ++index;
                continue;
            case '\t':
                out += "\\t";
                ++index;
                continue;
            default:
                break;
        }
        if (byte < 0x20) {
            out += "\\u00";
            out.push_back(kHexDigits[byte >> 4]);
            out.push_back(kHexDigits[byte & 0x0F]);
            ++index;
            continue;
        }
        if (byte < 0x80) {
            out.push_back(static_cast<char>(byte));
            ++index;
            continue;
        }
        // A well-formed sequence is copied byte for byte; every byte outside one becomes U+FFFD, so the document
        // stays valid JSON whatever the file held.
        const size_t length = Utf8LeadLength(byte);
        if (length != 0 && index + length <= text.size() &&
            ce::config_text::IsValidUtf8(text.substr(index, length))) {
            out.append(text.data() + index, length);
            index += length;
            continue;
        }
        out += "\xEF\xBF\xBD";
        ++index;
    }
    out.push_back('"');
}

}  // namespace ce::config
