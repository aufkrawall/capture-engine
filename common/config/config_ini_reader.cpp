#include "config_ini_reader.h"

#include <windows.h>

namespace ce::config_text {
namespace {

bool IsBlank(wchar_t ch) {
    return ch == L' ' || ch == L'\t';
}

std::wstring_view TrimBlanks(std::wstring_view text) {
    size_t begin = 0;
    size_t end = text.size();
    while (begin < end && IsBlank(text[begin])) {
        ++begin;
    }
    while (end > begin && IsBlank(text[end - 1])) {
        --end;
    }
    return text.substr(begin, end - begin);
}

bool NamesEqual(std::wstring_view lhs, std::wstring_view rhs) {
    if (lhs.size() != rhs.size()) {
        return false;
    }
    if (lhs.empty()) {
        return true;
    }
    return CompareStringOrdinal(lhs.data(), static_cast<int>(lhs.size()), rhs.data(), static_cast<int>(rhs.size()),
                                TRUE) == CSTR_EQUAL;
}

const IniSection* FindSection(const IniDocument& document, std::wstring_view name) {
    for (const IniSection& section : document.sections) {
        if (NamesEqual(section.name, name)) {
            return &section;
        }
    }
    return nullptr;
}

void ParseLine(std::wstring_view raw, IniDocument* document) {
    const std::wstring_view line = TrimBlanks(raw);
    if (line.empty() || line.front() == L';') {
        return;
    }
    if (line.front() == L'[') {
        std::wstring_view name = line.substr(1);
        const size_t close = name.find(L']');
        if (close != std::wstring_view::npos) {
            name = name.substr(0, close);
        }
        document->sections.push_back(IniSection{std::wstring(TrimBlanks(name)), {}});
        return;
    }
    if (document->sections.empty()) {
        return;
    }
    IniLine entry;
    const size_t equals = line.find(L'=');
    if (equals == std::wstring_view::npos) {
        entry.key = std::wstring(line);
    } else {
        entry.hasEquals = true;
        entry.key = std::wstring(TrimBlanks(line.substr(0, equals)));
        entry.value = std::wstring(TrimBlanks(line.substr(equals + 1)));
    }
    document->sections.back().lines.push_back(std::move(entry));
}

}  // namespace

std::wstring CodePageToWide(std::string_view text, unsigned codePage) {
    if (text.empty()) {
        return {};
    }
    const int length = MultiByteToWideChar(codePage, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0) {
        return {};
    }
    std::wstring wide(static_cast<size_t>(length), L'\0');
    MultiByteToWideChar(codePage, 0, text.data(), static_cast<int>(text.size()), wide.data(), length);
    return wide;
}

std::string WideToCodePage(std::wstring_view text, unsigned codePage, bool* lossy) {
    if (lossy) {
        *lossy = false;
    }
    if (text.empty()) {
        return {};
    }
    // CP_UTF8 rejects both the no-best-fit flag and a default character, and
    // represents every character anyway.
    const bool utf8 = codePage == CP_UTF8;
    const DWORD flags = utf8 ? 0 : WC_NO_BEST_FIT_CHARS;
    const char* defaultChar = utf8 ? nullptr : "?";
    BOOL usedDefault = FALSE;
    const int length = WideCharToMultiByte(codePage, flags, text.data(), static_cast<int>(text.size()), nullptr, 0,
                                           defaultChar, utf8 ? nullptr : &usedDefault);
    if (length <= 0) {
        if (lossy) {
            *lossy = true;
        }
        return {};
    }
    std::string narrow(static_cast<size_t>(length), '\0');
    usedDefault = FALSE;
    WideCharToMultiByte(codePage, flags, text.data(), static_cast<int>(text.size()), narrow.data(), length,
                        defaultChar, utf8 ? nullptr : &usedDefault);
    if (lossy) {
        *lossy = usedDefault != FALSE;
    }
    return narrow;
}

void RebuildIniSections(IniDocument* document) {
    document->sections.clear();
    for (const IniSourceLine& line : document->sourceLines) {
        ParseLine(CodePageToWide(line.text, CP_UTF8), document);
    }
}

IniDocument ParseUtf8Ini(std::string_view bytes) {
    IniDocument document;
    if (bytes.size() >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF &&
        static_cast<unsigned char>(bytes[1]) == 0xBB && static_cast<unsigned char>(bytes[2]) == 0xBF) {
        document.hasBom = true;
        bytes.remove_prefix(3);
    }
    // Lines end at CR LF, LF or a lone CR; the text after the last terminator is a line only if it
    // is not empty.
    size_t lineStart = 0;
    while (lineStart < bytes.size()) {
        size_t lineEnd = lineStart;
        while (lineEnd < bytes.size() && bytes[lineEnd] != '\r' && bytes[lineEnd] != '\n') {
            ++lineEnd;
        }
        IniSourceLine line;
        line.text.assign(bytes.substr(lineStart, lineEnd - lineStart));
        size_t next = lineEnd;
        if (lineEnd < bytes.size()) {
            const bool crlf = bytes[lineEnd] == '\r' && lineEnd + 1 < bytes.size() && bytes[lineEnd + 1] == '\n';
            next = lineEnd + (crlf ? 2 : 1);
            line.eol.assign(bytes.substr(lineEnd, next - lineEnd));
        }
        document.sourceLines.push_back(std::move(line));
        lineStart = next;
    }
    RebuildIniSections(&document);
    return document;
}

std::string SerializeIni(const IniDocument& document) {
    std::string text;
    if (document.hasBom) {
        text = "\xEF\xBB\xBF";
    }
    for (const IniSourceLine& line : document.sourceLines) {
        text += line.text;
        text += line.eol;
    }
    return text;
}

namespace {

// The value lookup, with the one step its two callers disagree about: whether a matching pair of quotes around the
// whole value is the value's punctuation or part of it. Everything else - the first section of the name, its first
// matching key, the blanks the parser trims - is the same answer either way.
bool LookupValueWide(const IniDocument& document, std::wstring_view section, std::wstring_view key,
                     unsigned valueCodePage, std::string* value, bool* lossy, bool stripOuterQuotes) {
    if (lossy) {
        *lossy = false;
    }
    const IniSection* found = FindSection(document, TrimBlanks(section));
    if (!found) {
        return false;
    }
    const std::wstring_view wantedKey = TrimBlanks(key);
    for (const IniLine& line : found->lines) {
        if (!line.hasEquals || !NamesEqual(line.key, wantedKey)) {
            continue;
        }
        std::wstring_view result = line.value;
        const bool oneQuotePair = result.size() >= 2 && (result.front() == L'"' || result.front() == L'\'') &&
                                  result.back() == result.front();
        if (oneQuotePair && stripOuterQuotes) {
            result = result.substr(1, result.size() - 2);
        } else if (oneQuotePair && result.size() == 2) {
            // A pair with nothing between it spells the empty value in the read that keeps quotes, exactly as it does
            // in the read that strips them: `key=""` is how a writer clears a value, and it is the only shape where
            // keeping the pair would turn "nothing" into something. That something is a command line of two quote
            // characters, which no launcher accepts, so the verbatim read answers it as the empty text.
            result = std::wstring_view{};
        }
        if (value) {
            *value = WideToCodePage(result, valueCodePage, lossy);
        }
        return true;
    }
    return false;
}

}  // namespace

bool LookupIniValueWide(const IniDocument& document, std::wstring_view section, std::wstring_view key,
                        unsigned valueCodePage, std::string* value, bool* lossy) {
    return LookupValueWide(document, section, key, valueCodePage, value, lossy, true);
}

bool LookupIniValueWideVerbatim(const IniDocument& document, std::wstring_view section, std::wstring_view key,
                                unsigned valueCodePage, std::string* value, bool* lossy) {
    return LookupValueWide(document, section, key, valueCodePage, value, lossy, false);
}

bool LookupIniValue(const IniDocument& document, std::string_view section, std::string_view key, unsigned codePage,
                    std::string* value, bool* lossy) {
    return LookupIniValueWide(document, CodePageToWide(section, codePage), CodePageToWide(key, codePage), codePage,
                              value, lossy);
}

bool IniNamesEqual(std::string_view left, std::string_view right) {
    const std::wstring leftWide = CodePageToWide(left, CP_UTF8);
    const std::wstring rightWide = CodePageToWide(right, CP_UTF8);
    return NamesEqual(TrimBlanks(leftWide), TrimBlanks(rightWide));
}

bool IniNameStartsWith(std::string_view name, std::string_view prefix) {
    const std::wstring nameWide = CodePageToWide(name, CP_UTF8);
    const std::wstring prefixWide = CodePageToWide(prefix, CP_UTF8);
    const std::wstring_view trimmedName = TrimBlanks(nameWide);
    const std::wstring_view trimmedPrefix = TrimBlanks(prefixWide);
    if (trimmedName.size() < trimmedPrefix.size()) {
        return false;
    }
    return NamesEqual(trimmedName.substr(0, trimmedPrefix.size()), trimmedPrefix);
}

std::vector<IniStoredValue> IniStoredValues(const IniDocument& document) {
    const auto listed = [](const std::vector<std::wstring>& names, std::wstring_view name) {
        for (const std::wstring& seen : names) {
            if (NamesEqual(seen, name)) {
                return true;
            }
        }
        return false;
    };
    std::vector<IniStoredValue> stored;
    std::vector<std::wstring> sections;
    for (const IniSection& section : document.sections) {
        if (listed(sections, section.name)) {
            continue;
        }
        sections.push_back(section.name);
        std::vector<std::wstring> keys;
        for (const IniLine& line : section.lines) {
            if (!line.hasEquals || listed(keys, line.key)) {
                continue;
            }
            keys.push_back(line.key);
            // The lookup is the authority on the text, so a quote pair is stripped exactly as a read strips it.
            std::string value;
            if (!LookupIniValueWide(document, section.name, line.key, CP_UTF8, &value)) {
                continue;
            }
            stored.push_back(IniStoredValue{WideToCodePage(section.name, CP_UTF8),
                                            WideToCodePage(line.key, CP_UTF8), std::move(value)});
        }
    }
    return stored;
}

std::vector<std::string> IniSectionNames(const IniDocument& document, unsigned codePage) {
    std::vector<std::string> names;
    names.reserve(document.sections.size());
    for (const IniSection& section : document.sections) {
        names.push_back(WideToCodePage(section.name, codePage));
    }
    return names;
}

bool IniSectionLines(const IniDocument& document, std::string_view section, unsigned codePage,
                     std::vector<std::string>* lines) {
    const IniSection* found = FindSection(document, TrimBlanks(CodePageToWide(section, codePage)));
    if (!found) {
        return false;
    }
    if (lines) {
        lines->clear();
        for (const IniLine& line : found->lines) {
            lines->push_back(WideToCodePage(line.hasEquals ? line.key + L"=" + line.value : line.key, codePage));
        }
    }
    return true;
}

}  // namespace ce::config_text
