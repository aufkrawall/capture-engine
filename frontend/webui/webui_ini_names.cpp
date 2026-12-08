// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The rules of webui_ini_names.h: the comparison a config.ini lookup uses, the names and values a document the routes
// build can hold, and the profile name a page makes out of typed text.
#include "frontend/webui/webui_ini_names.h"

#include <windows.h>

#include <algorithm>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

namespace ce::frontend::webui::ini_names {
namespace {

// A name in the form the comparison needs: UTF-8 read as UTF-16 with the blanks around it dropped. A text the
// conversion or the trim leaves nothing of is the empty name.
std::wstring TrimmedWide(std::string_view text) {
    if (text.empty())
        return {};
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0)
        return {};
    std::wstring wide(static_cast<size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), length);
    const size_t first = wide.find_first_not_of(L" \t");
    if (first == std::wstring::npos)
        return {};
    return wide.substr(first, wide.find_last_not_of(L" \t") - first + 1);
}

// The comparison itself: the same number of UTF-16 units, compared with ignoreCase over the whole range.
bool WideNamesEqual(std::wstring_view left, std::wstring_view right) {
    if (left.size() != right.size())
        return false;
    if (left.empty())
        return true;
    return CompareStringOrdinal(left.data(), static_cast<int>(left.size()), right.data(),
                                static_cast<int>(right.size()), TRUE) == CSTR_EQUAL;
}

// One byte a profile name made from text can hold: printable text and the bytes of a multi-byte UTF-8 sequence (0x80
// and up, kept as they are), but none of the bytes a section header or a key line cannot carry ('=', '[', ']') and no
// ';' - it is dropped wherever it lands, so a name never depends on where a ';' would have started a comment. Control
// bytes go with them, because a name reaches a document as one line.
bool IsNameByte(unsigned char byte) {
    if (byte < 0x20 || byte == 0x7F)
        return false;
    return byte != '=' && byte != '[' && byte != ']' && byte != ';';
}

// The first `room` bytes of `name`, without the rest of a UTF-8 sequence the cut would end on and without a blank it
// would leave at the end: a cut name is still a name a section header can hold.
std::string CutToBound(std::string_view name, size_t room) {
    if (name.size() <= room)
        return std::string(name);
    size_t end = room;
    // A continuation byte at the cut means the cut sits inside a sequence: step back to that sequence's lead byte.
    while (end > 0 && (static_cast<unsigned char>(name[end]) & 0xC0) == 0x80)
        --end;
    while (end > 0 && name[end - 1] == ' ')
        --end;
    return std::string(name.substr(0, end));
}

}  // namespace

bool NamesEqual(std::string_view left, std::string_view right) {
    return WideNamesEqual(TrimmedWide(left), TrimmedWide(right));
}

bool NameStartsWith(std::string_view name, std::string_view prefix) {
    const std::wstring nameWide = TrimmedWide(name);
    const std::wstring prefixWide = TrimmedWide(prefix);
    if (nameWide.size() < prefixWide.size())
        return false;
    return WideNamesEqual(std::wstring_view(nameWide).substr(0, prefixWide.size()), prefixWide);
}

bool ContainsName(const std::vector<std::string>& names, std::string_view name) {
    return std::any_of(names.begin(), names.end(),
                       [name](const std::string& known) { return NamesEqual(known, name); });
}

bool IsWritableName(std::string_view name) {
    if (name.empty())
        return false;
    if (name.front() == ';' || name.front() == '[')
        return false;
    for (const char character : name) {
        if (character == '\r' || character == '\n' || character == '\0' || character == '=' || character == '[' ||
            character == ']') {
            return false;
        }
    }
    return true;
}

bool IsWritableValue(std::string_view value) {
    for (const char character : value) {
        if (character == '\r' || character == '\n' || character == '\0')
            return false;
    }
    return true;
}

std::string ProfileSectionName(std::string_view profile) {
    std::string section(kProfileSectionPrefix);
    section += profile;
    return section;
}

std::string ProfileNameFromText(std::string_view text) {
    std::string name;
    bool blank_seen = false;  // a run of blanks since the last kept byte; one blank stands for it
    for (const char character : text) {
        const unsigned char byte = static_cast<unsigned char>(character);
        if (byte == ' ' || byte == '\t') {
            blank_seen = !name.empty();  // blanks before the first kept byte are not part of a name
            continue;
        }
        if (!IsNameByte(byte))
            continue;
        if (blank_seen) {
            name.push_back(' ');
            blank_seen = false;
        }
        name.push_back(character);
    }
    if (name.size() > kMaxProfileNameBytes)
        name = CutToBound(name, kMaxProfileNameBytes);
    return name.empty() ? std::string(kFallbackProfileName) : name;
}

bool SplitSettingAddress(std::string_view address, std::string& section, std::string& key) {
    const size_t dot = address.find('.');
    if (dot == std::string_view::npos || dot == 0 || dot + 1 >= address.size())
        return false;
    size_t split = dot;
    const std::string_view family = address.substr(0, dot);
    const bool numbered = std::any_of(std::begin(kNumberedSectionFamilies), std::end(kNumberedSectionFamilies),
                                      [family](std::string_view known) { return NamesEqual(family, known); });
    if (numbered) {
        // "<family>.<digits>.<key>": the digits run to the next dot, and only a run of digits is a member's number.
        size_t end = dot + 1;
        while (end < address.size() && address[end] >= '0' && address[end] <= '9')
            ++end;
        if (end > dot + 1 && end < address.size() && address[end] == '.')
            split = end;
    }
    if (split + 1 >= address.size())
        return false;
    section.assign(address.substr(0, split));
    key.assign(address.substr(split + 1));
    return true;
}

std::string UniqueProfileName(std::string_view desired, const std::vector<std::string>& existing) {
    // The base is this unit's own rule, never the caller's raw text, so every candidate below is a name a section can
    // hold even when the page hands over what a person typed.
    std::string base = ProfileNameFromText(desired);
    if (!ContainsName(existing, base))
        return base;
    // At most `existing.size()` numbers can be taken, so one of the next `existing.size() + 1` is free.
    for (size_t number = 2; number <= existing.size() + 2; ++number) {
        const std::string suffix = " " + std::to_string(number);
        std::string candidate = CutToBound(base, kMaxProfileNameBytes - suffix.size());
        candidate += suffix;
        if (!ContainsName(existing, candidate))
            return candidate;
    }
    return base;  // unreachable: the loop above cannot run out of free numbers
}

}  // namespace ce::frontend::webui::ini_names
