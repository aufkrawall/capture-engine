#pragma once

#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

namespace ce::hook_diag_isolate {

inline constexpr const char* kEnvVarName = "CE_HOOK_ISOLATE";
inline constexpr const wchar_t* kMarkerFileNameW = L"hook_diag_isolate.txt";
inline constexpr const char* kMarkerFileNameA = "hook_diag_isolate.txt";

inline constexpr uint32_t kNone = 0;
inline constexpr uint32_t kSkipPrimaryExeIat = 1u << 0;
inline constexpr uint32_t kSkipFatalHooks = 1u << 1;
inline constexpr uint32_t kSkipLdrLoadDllHook = 1u << 2;
inline constexpr uint32_t kSkipStreamlineNgxHooks = 1u << 3;
inline constexpr uint32_t kSkipOpenGLHooks = 1u << 4;
inline constexpr uint32_t kSkipCrashHandler = 1u << 5;
inline constexpr uint32_t kForceDormant = 1u << 6;

// Convenience presets for single-build isolation without editing multiple flags.
inline constexpr uint32_t kPresetSafeProbe =
    kSkipPrimaryExeIat | kSkipFatalHooks | kSkipLdrLoadDllHook;
inline constexpr uint32_t kPresetMinimalDx12 =
    kSkipPrimaryExeIat | kSkipFatalHooks | kSkipLdrLoadDllHook | kSkipStreamlineNgxHooks | kSkipOpenGLHooks;
inline constexpr uint32_t kPresetAllHooks =
    kPresetMinimalDx12 | kSkipCrashHandler;

struct ParseResult {
    uint32_t mask = kNone;
    uint32_t matchedLines = 0;
    uint32_t unknownTokenCount = 0;
    char firstUnknownToken[48] = {};
};

namespace detail {

inline std::string_view TrimAscii(std::string_view text) {
    while (!text.empty() && static_cast<unsigned char>(text.front()) <= ' ') {
        text.remove_prefix(1);
    }
    while (!text.empty() && static_cast<unsigned char>(text.back()) <= ' ') {
        text.remove_suffix(1);
    }
    return text;
}

inline std::string_view StripOptionalQuotes(std::string_view text) {
    text = TrimAscii(text);
    if (text.size() >= 2 && ((text.front() == '"' && text.back() == '"') ||
                             (text.front() == '\'' && text.back() == '\''))) {
        text.remove_prefix(1);
        text.remove_suffix(1);
    }
    return TrimAscii(text);
}

inline std::string_view BaseNameAscii(std::string_view path) {
    const size_t slash = path.find_last_of("\\/");
    return slash == std::string_view::npos ? path : path.substr(slash + 1);
}

inline bool EqualsIgnoreCaseAscii(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        const char ca = static_cast<char>(std::tolower(static_cast<unsigned char>(a[i])));
        const char cb = static_cast<char>(std::tolower(static_cast<unsigned char>(b[i])));
        if (ca != cb) {
            return false;
        }
    }
    return true;
}

inline bool IsTokenSeparator(char ch) {
    return ch == ',' || ch == ';' || ch == '|' || static_cast<unsigned char>(ch) <= ' ';
}

inline uint32_t ParseSingleToken(std::string_view token, bool& recognized) {
    recognized = true;
    if (EqualsIgnoreCaseAscii(token, "none") || EqualsIgnoreCaseAscii(token, "off") || token == "0") {
        return kNone;
    }
    if (EqualsIgnoreCaseAscii(token, "no_exe_iat") || EqualsIgnoreCaseAscii(token, "skip_exe_iat")) {
        return kSkipPrimaryExeIat;
    }
    if (EqualsIgnoreCaseAscii(token, "no_fatal_hooks") || EqualsIgnoreCaseAscii(token, "skip_fatal_hooks")) {
        return kSkipFatalHooks;
    }
    if (EqualsIgnoreCaseAscii(token, "no_ldr_hook") || EqualsIgnoreCaseAscii(token, "skip_ldr_hook")) {
        return kSkipLdrLoadDllHook;
    }
    if (EqualsIgnoreCaseAscii(token, "no_sl_ngx_hooks") || EqualsIgnoreCaseAscii(token, "skip_sl_ngx_hooks")) {
        return kSkipStreamlineNgxHooks;
    }
    if (EqualsIgnoreCaseAscii(token, "no_opengl_hooks") || EqualsIgnoreCaseAscii(token, "skip_opengl_hooks")) {
        return kSkipOpenGLHooks;
    }
    if (EqualsIgnoreCaseAscii(token, "no_crash_handler") || EqualsIgnoreCaseAscii(token, "skip_crash_handler")) {
        return kSkipCrashHandler;
    }
    if (EqualsIgnoreCaseAscii(token, "dormant") || EqualsIgnoreCaseAscii(token, "minimal_attach")) {
        return kForceDormant;
    }
    if (EqualsIgnoreCaseAscii(token, "safe_probe")) {
        return kPresetSafeProbe;
    }
    if (EqualsIgnoreCaseAscii(token, "minimal_dx12")) {
        return kPresetMinimalDx12;
    }
    if (EqualsIgnoreCaseAscii(token, "all_hooks")) {
        return kPresetAllHooks;
    }
    recognized = false;
    return kNone;
}

inline size_t FindProcessSeparatorColon(std::string_view line) {
    // Ignore colons inside quotes (e.g. "E:\Games\Dead Space.exe": safe_probe)
    // and an unquoted Windows drive-letter colon (e.g. E:\Games\Dead Space.exe: safe_probe).
    char quote = '\0';
    for (size_t i = 0; i < line.size(); ++i) {
        const char ch = line[i];
        if (quote != '\0') {
            if (ch == quote) {
                quote = '\0';
            }
            continue;
        }
        if (ch == '"' || ch == '\'') {
            quote = ch;
            continue;
        }
        if (ch == ':') {
            if (i == 1 && std::isalpha(static_cast<unsigned char>(line[0]))) {
                continue;
            }
            return i;
        }
    }
    return std::string_view::npos;
}

inline bool ProcessMatchesSelector(std::string_view selector, std::string_view processName) {
    const std::string_view cleaned = StripOptionalQuotes(selector);
    if (cleaned.empty() || cleaned == "*") {
        return true;
    }
    const std::string_view expectedBase = BaseNameAscii(cleaned);
    const std::string_view actualBase = BaseNameAscii(TrimAscii(processName));
    return !expectedBase.empty() && !actualBase.empty() && EqualsIgnoreCaseAscii(expectedBase, actualBase);
}

}  // namespace detail

// Parses a diagnostic hook-isolation specification from `CE_HOOK_ISOLATE` or
// `hook_diag_isolate.txt`. Each non-empty, non-`#` line is either `<flags>` or
// `<process.exe>: <flags>`, with flags separated by commas, semicolons, pipes
// or whitespace. Matching lines OR their masks together.
inline ParseResult ParseSpecification(std::string_view text, std::string_view processName) {
    ParseResult result;
    // Strip optional UTF-8 BOM produced by Windows editors such as Notepad.
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF) {
        text.remove_prefix(3);
    }

    size_t pos = 0;
    while (pos < text.size()) {
        size_t end = text.find('\n', pos);
        if (end == std::string_view::npos) {
            end = text.size();
        }
        std::string_view line = detail::TrimAscii(text.substr(pos, end - pos));
        pos = end + 1;

        if (line.empty() || line.front() == '#') {
            continue;
        }
        // Strip inline `#` comments.
        const size_t hashPos = line.find('#');
        if (hashPos != std::string_view::npos) {
            line = detail::TrimAscii(line.substr(0, hashPos));
            if (line.empty()) {
                continue;
            }
        }

        std::string_view flagsText = line;
        const size_t colon = detail::FindProcessSeparatorColon(line);
        if (colon != std::string_view::npos) {
            const std::string_view selector = line.substr(0, colon);
            if (!detail::ProcessMatchesSelector(selector, processName)) {
                continue;
            }
            flagsText = detail::TrimAscii(line.substr(colon + 1));
        }

        ++result.matchedLines;
        size_t tokenPos = 0;
        while (tokenPos < flagsText.size()) {
            while (tokenPos < flagsText.size() && detail::IsTokenSeparator(flagsText[tokenPos])) {
                ++tokenPos;
            }
            if (tokenPos >= flagsText.size()) {
                break;
            }
            size_t tokenEnd = tokenPos;
            while (tokenEnd < flagsText.size() && !detail::IsTokenSeparator(flagsText[tokenEnd])) {
                ++tokenEnd;
            }
            const std::string_view token = flagsText.substr(tokenPos, tokenEnd - tokenPos);
            tokenPos = tokenEnd;

            bool recognized = false;
            const uint32_t bits = detail::ParseSingleToken(token, recognized);
            if (recognized) {
                result.mask |= bits;
            } else {
                if (result.unknownTokenCount == 0) {
                    const size_t copyLen = token.size() < sizeof(result.firstUnknownToken) - 1
                                               ? token.size()
                                               : sizeof(result.firstUnknownToken) - 1;
                    std::memcpy(result.firstUnknownToken, token.data(), copyLen);
                    result.firstUnknownToken[copyLen] = '\0';
                }
                ++result.unknownTokenCount;
            }
        }
    }
    return result;
}

inline std::string FormatMask(uint32_t mask) {
    if (mask == kNone) {
        return "none";
    }
    struct Entry {
        uint32_t bit;
        const char* name;
    };
    static constexpr Entry kEntries[] = {
        {kSkipPrimaryExeIat, "no_exe_iat"},
        {kSkipFatalHooks, "no_fatal_hooks"},
        {kSkipLdrLoadDllHook, "no_ldr_hook"},
        {kSkipStreamlineNgxHooks, "no_sl_ngx_hooks"},
        {kSkipOpenGLHooks, "no_opengl_hooks"},
        {kSkipCrashHandler, "no_crash_handler"},
        {kForceDormant, "dormant"},
    };
    std::string out;
    for (const Entry& entry : kEntries) {
        if ((mask & entry.bit) != 0) {
            if (!out.empty()) {
                out.push_back(',');
            }
            out.append(entry.name);
        }
    }
    return out.empty() ? std::string("none") : out;
}

}  // namespace ce::hook_diag_isolate
