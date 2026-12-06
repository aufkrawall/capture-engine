#pragma once

#include "config.h"

#include "common/graphics/mip_mapping_policy.h"

#include "common/platform/monitor_selection.h"

#include "config_resource.h"

#include "config_source.h"

#include "config_text_encoding.h"

#include <windows.h>

#include <algorithm>

#include <atomic>

#include <cctype>

#include <cerrno>

#include <climits>

#include <cmath>

#include <cstring>

#include <cstdlib>

#include <set>

#include <sstream>

#include "common/logging/logging.h"

// LogInfo/LogDebug for LoadConfig's narrative; silent under ScopedQuietConfigLog.
void ConfigLogInfo(const char* format, ...) __attribute__((format(printf, 1, 2)));
void ConfigLogDebug(const char* format, ...) __attribute__((format(printf, 1, 2)));

// Hands a loader warning to the diagnostics sink of the load running on this thread (a no-op
// without one). The log line is the caller's: every site logs exactly what it always logged and
// reports here as well. Section, key and message are active-code-page text, as the loader
// handles them; the sink receives UTF-8. The sink is independent of the logger: it also gets
// warnings the logger would drop (logging off, suppression budget spent).
void ReportConfigDiagnostic(ConfigDiagnosticKind kind, const std::string& section, const std::string& key,
                            const std::string& message);
// The same for text that is already UTF-8 (the unknown-key pass reads names from the document).
void AddConfigDiagnosticUtf8(ConfigDiagnosticKind kind, std::string section, std::string key, std::string message);
// The diagnostics sink of the load running on this thread, or null.
ConfigDiagnostics* CurrentConfigDiagnostics();

// Installs `diagnostics` as the sink of the loads on this thread for its lifetime (nullptr: none).
class ScopedConfigDiagnostics {
public:
    explicit ScopedConfigDiagnostics(ConfigDiagnostics* diagnostics);
    ~ScopedConfigDiagnostics();
    ScopedConfigDiagnostics(const ScopedConfigDiagnostics&) = delete;
    ScopedConfigDiagnostics& operator=(const ScopedConfigDiagnostics&) = delete;

private:
    ConfigDiagnostics* previous_;
};

#include "common/platform/strict_float_parse.h"

#include "common/platform/strict_integer_parse.h"

std::string Trim(const std::string& s, const char* chars = " \t\r\n\"()");

std::string NormalizeCaptureMethod(const std::string& val, const char* section);

bool IsInjectCaptureMethod(const std::string& val);

bool IsWgcCaptureMethod(const std::string& val);

bool IsDxgiDupCaptureMethod(const std::string& val);

bool IsScreenGrabCaptureMethod(const std::string& val);

bool IsAutoCaptureMethod(const std::string& val);

bool IsVideoCaptureDisabledMethod(const std::string& val);

bool ParseBool(const std::string& val);

uint32_t ParseDlssPreset(const std::string& val);

uint32_t ParseDlssRRPreset(const std::string& val);

uint32_t ParseDlssFGPreset(const std::string& val);

float ParseDlssSharpening(const std::string& val);
uint8_t ParseNgxOtaMode(const std::string& val);
uint8_t ParseNgxLogLevel(const std::string& val);

int ParseDlssFGFactor(const std::string& val);

uint8_t ParseDlssFGMode(const std::string& val);
uint8_t ParseDlssFGCount(const std::string& val);
uint16_t ParseDlssFGTargetFps(const std::string& val);

AppConfig::HotkeyConfig ParseHotkey(const std::string& val, const char* configKey, const char* fallbackName);

inline void LogInvalidConfigBoundary(const char* section, const char* key, const std::string& value,
                                     const std::string& fallback) {
    ReportConfigDiagnostic(ConfigDiagnosticKind::kInvalidValue, section ? section : "", key ? key : "",
                           "'" + value + "' is invalid; using documented default '" + fallback + "'");
    // The suppression budget counts warnings that are actually written. A
    // warning raised before Log_Init (the initial LoadConfig runs first) is
    // dropped by LogWarn either way, and must not silently exhaust the budget
    // of the logging-active phase - config reloads and the media child - behind
    // it.
    if (!Log_IsEnabled(LogLevel::Warn)) {
        return;
    }
    static std::atomic<uint32_t> logged{0};
    const uint32_t index = logged.fetch_add(1, std::memory_order_relaxed);
    if (index < 64) {
        LogWarn("Config: [%s] %s='%s' is invalid; using documented default '%s'", section, key, value.c_str(),
                fallback.c_str());
    } else if (index == 64) {
        LogWarn("Config: further invalid-value diagnostics are suppressed for this process");
    }
}

inline void LogApplicationProfileWarning(const std::string& section, const std::string& message) {
    ReportConfigDiagnostic(ConfigDiagnosticKind::kProfile, section, "", message);
    static std::atomic<uint32_t> logged{0};
    const uint32_t index = logged.fetch_add(1, std::memory_order_relaxed);
    if (index < 32) {
        LogWarn("Config: [%s] %s", section.c_str(), message.c_str());
    } else if (index == 32) {
        LogWarn("Config: further application-profile diagnostics are suppressed for this process");
    }
}

// Reserved per-process profile keys. These identify which process a profile
// applies to, so they must never be
// reused as override *values* for another section's same-named key. In
// particular the per-source process name in [AppAudio.N] must not be rewritten
// to the running game: doing so collapsed every app-audio source onto one PID
// and summed identical captures into a track, producing comb-filter ("metallic")
// audio. See the GetStr override fallback in LoadConfig.
inline bool IsReservedOverrideSelectorKey(const char* key) {
    if (!key)
        return false;
    std::string lowered = key;
    std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return lowered == "process" || lowered == "processname";
}

inline std::string NormalizePseudoOverlayProcessList(const std::string& raw) {
    std::stringstream ss(raw);
    std::string item;
    std::string normalized;
    bool first = true;

    while (std::getline(ss, item, '|')) {
        std::string trimmed = Trim(item, " \t\r\n\"");
        if (trimmed.empty())
            continue;

        if (!first)
            normalized += '|';
        normalized += trimmed;
        first = false;
    }

    return normalized;
}

inline std::string NormalizePriorityString(const std::string& val, const char* fallback, bool allowOff) {
    std::string normalized = Trim(val);
    std::transform(normalized.begin(), normalized.end(), normalized.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    std::replace(normalized.begin(), normalized.end(), '-', '_');

    if (allowOff &&
        (normalized == "off" || normalized == "none" || normalized == "disabled" || normalized == "disable")) {
        return "off";
    }
    if (allowOff && normalized == "auto") {
        return "auto";
    }
    if (normalized == "idle" || normalized == "below_normal" || normalized == "normal" ||
        normalized == "above_normal" || normalized == "high" || normalized == "realtime") {
        return normalized;
    }

    return fallback;
}

// Split string by unquoted colons (quotes prevent splitting)
inline std::vector<std::string> SplitUnquoted(const std::string& s) {
    std::vector<std::string> parts;
    std::string current;
    bool inQuotes = false;
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (c == '"') {
            inQuotes = !inQuotes;
            current += c;
        } else if (c == ':' && !inQuotes) {
            parts.push_back(current);
            current.clear();
        } else {
            current += c;
        }
    }
    parts.push_back(current);
    return parts;
}

// A drive-letter path is a process selector even though its first colon has the
// same character as the legacy process:window:mode separator. Quoting remains
// available when a path also needs a window title or match mode.
inline bool IsUnquotedWindowsDrivePath(const std::string& value) {
    if (value.empty() || value.front() == '"')
        return false;
    const auto isSeparator = [](char ch) { return ch == '\\' || ch == '/'; };
    if (value.size() >= 3 && std::isalpha(static_cast<unsigned char>(value[0])) && value[1] == ':' &&
        isSeparator(value[2]))
        return true;
    // \\?\C:\... and //?/C:/... are Windows extended-length paths.
    return value.size() >= 7 && isSeparator(value[0]) && isSeparator(value[1]) && value[2] == '?' &&
           isSeparator(value[3]) && std::isalpha(static_cast<unsigned char>(value[4])) && value[5] == ':' &&
           isSeparator(value[6]);
}

// Strip surrounding quotes from a string
inline std::string StripOuterQuotes(const std::string& s) {
    if (s.size() >= 2 && s.front() == '"' && s.back() == '"') {
        return s.substr(1, s.size() - 2);
    }
    return s;
}

// Check if string is a known match mode keyword
inline bool IsMatchModeKeyword(const std::string& s) {
    std::string lower = s;
    std::transform(lower.begin(), lower.end(), lower.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return lower == "exact" || lower == "contains" || lower == "contains_or_class" ||
           lower == "title_executable" || lower == "title_exec" || lower == "title_type" ||
           lower == "title_class";
}

// Parse "process:window:mode" format into a WhitelistEntry
// Examples:
//   game.exe                     -> pattern=game.exe
//   "Game.exe":"My Window"       -> pattern=Game.exe, windowName=My Window
//   game.exe:exact               -> pattern=game.exe, mode=exact
//   :"My Window":title_type      -> windowName=My Window, mode=title_type
//   "Game: DX12.exe":"Win: dow":title_exec -> pattern=Game: DX12.exe, windowName=Win: dow, mode=title_executable
inline WhitelistEntry ParseEntry(const std::string& raw) {
    WhitelistEntry entry;
    std::vector<std::string> segments = SplitUnquoted(raw);

    if (segments.empty())
        return entry;

    // Check if last segment is a match mode keyword
    MatchMode mode = MatchMode::kExact;
    size_t count = segments.size();
    if (count >= 2 && IsMatchModeKeyword(segments.back())) {
        mode = ParseMatchMode(segments.back());
        --count;
    }

    // Map segments: last=window, second-last=process (if available)
    if (count >= 2) {
        entry.pattern = Trim(StripOuterQuotes(segments[count - 2]));
        entry.windowName = Trim(StripOuterQuotes(segments[count - 1]));
    } else if (count == 1) {
        // Single segment: determine if it's process or window
        std::string val = Trim(StripOuterQuotes(segments[0]));
        std::string lower = val;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        if (lower.size() > 4 &&
            (lower.substr(lower.size() - 4) == ".exe" || lower.substr(lower.size() - 4) == ".com" ||
             lower.substr(lower.size() - 4) == ".scr" || lower.substr(lower.size() - 4) == ".bat")) {
            entry.pattern = val;
        } else if (!val.empty()) {
            // Treat as window name (for wgc_window_detection)
            entry.windowName = val;
        }
    }
    entry.mode = mode;
    return entry;
}

inline std::string Lowercase(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return value;
}

inline std::vector<std::string> EnumerateIniSections(const ConfigSource& source) {
    return source.SectionNames();
}

inline std::string ReadLiteralIniValue(const ConfigSource& source, const std::string& section, const char* key,
                                       const char* fallback) {
    return Trim(source.ReadValue(section.c_str(), key, fallback));
}

inline std::string ReadLiteralIniValueUtf8(const ConfigSource& source, const std::string& section, const char* key,
                                           const char* fallback) {
    // Process selectors keep their quote structure: quotes protect colons
    // inside a drive path when process:window:mode syntax follows it.
    return Trim(source.ReadValueUtf8(section.c_str(), key, fallback), " \t\r\n");
}

inline std::string ReadVerbatimIniValueUtf8(const ConfigSource& source, const std::string& section, const char* key,
                                            const char* fallback) {
    // A command line is the one value whose quotes are its own grammar: `"C:\Program Files\game.exe" --fullscreen`
    // is a quoted path and its arguments, and `"C:\Program Files\game.exe"` alone is that path as one argument. Every
    // other read removes a pair of quotes that encloses the whole value - the file's way of saying "one string" -
    // which for a command line would merge the path with what follows it. This read answers the line's own text, and
    // only the key that holds a command line uses it.
    return source.ReadValueUtf8Verbatim(section.c_str(), key, fallback);
}

inline bool TargetsOverlap(const WhitelistEntry& lhs, const WhitelistEntry& rhs) {
    if (lhs.HasProcess() && rhs.HasProcess()) {
        if (ce::config::SelectorEqualsInsensitive(std::wstring_view(ce::utf8::ToWide(lhs.pattern)),
                                                  std::wstring_view(ce::utf8::ToWide(rhs.pattern))))
            return true;
    }
    if (lhs.HasWindow() && rhs.HasWindow()) {
        return _stricmp(lhs.windowName.c_str(), rhs.windowName.c_str()) == 0;
    }
    return false;
}

inline ApplicationInjectionMode ParseLegacyApplicationInjectionMode(const std::string& section, std::string value,
                                                                     bool legacy) {
    if (legacy)
        return ApplicationInjectionMode::kCapture;

    value = Lowercase(Trim(value));
    if (value == "capture" || value == "normal" || value == "inject")
        return ApplicationInjectionMode::kCapture;
    if (value == "overlay" || value == "overlay_only")
        return ApplicationInjectionMode::kOverlay;
    if (value.empty() || value == "none" || value == "off" || value == "disabled")
        return ApplicationInjectionMode::kNone;

    LogInvalidConfigBoundary(section.c_str(), "injection_mode", value, "none");
    return ApplicationInjectionMode::kNone;
}

inline ApplicationDllInjection ParseApplicationDllInjection(const std::string& section, std::string value) {
    value = Lowercase(Trim(value));
    std::replace(value.begin(), value.end(), '-', '_');
    if (value == "when_needed")
        return ApplicationDllInjection::kWhenNeeded;
    if (value == "always")
        return ApplicationDllInjection::kAlways;
    if (value.empty() || value == "never")
        return ApplicationDllInjection::kNever;

    LogInvalidConfigBoundary(section.c_str(), "dll_injection", value, "never");
    return ApplicationDllInjection::kNever;
}

inline ApplicationVideoCapture ParseApplicationVideoCapture(const std::string& section, std::string value,
                                                             ApplicationVideoCapture fallback) {
    value = Lowercase(Trim(value));
    std::replace(value.begin(), value.end(), '-', '_');
    if (value == "inherit" || value == "global" || value == "default")
        return ApplicationVideoCapture::kInherit;
    if (value == "inject")
        return ApplicationVideoCapture::kInject;
    if (value == "wgc" || value == "screengrab" || value == "framegrab")
        return ApplicationVideoCapture::kWgc;
    if (value == "dxgi_dup" || value == "desktop_dup" || value == "duplication" || value == "dxgi_duplication")
        return ApplicationVideoCapture::kDxgiDup;
    if (value == "none" || value == "off" || value == "disabled")
        return ApplicationVideoCapture::kNone;

    const char* fallbackName = fallback == ApplicationVideoCapture::kInherit ? "inherit" : "none";
    LogInvalidConfigBoundary(section.c_str(), "video_capture", value, fallbackName);
    return fallback;
}

inline ApplicationVideoCapture CaptureMethodToApplicationMode(const std::string& method) {
    if (IsInjectCaptureMethod(method))
        return ApplicationVideoCapture::kInject;
    if (IsWgcCaptureMethod(method))
        return ApplicationVideoCapture::kWgc;
    if (IsDxgiDupCaptureMethod(method))
        return ApplicationVideoCapture::kDxgiDup;
    if (IsVideoCaptureDisabledMethod(method))
        return ApplicationVideoCapture::kNone;
    return ApplicationVideoCapture::kInherit;
}

// Helper to parse generic
template <typename T>
T ParseValue(const std::string& val) {
    if (val.empty())
        return T{};
    std::stringstream ss(val);
    T res;
    ss >> res;
    return res;
}

inline bool ReadTextFile(const std::string& path, std::string& out) {
    out.clear();
    HANDLE file = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }

    LARGE_INTEGER size = {};
    if (!GetFileSizeEx(file, &size) || size.QuadPart < 0 || size.QuadPart > 16 * 1024 * 1024) {
        CloseHandle(file);
        return false;
    }

    out.resize(static_cast<size_t>(size.QuadPart));
    DWORD read = 0;
    if (!out.empty() && !ReadFile(file, out.data(), static_cast<DWORD>(out.size()), &read, nullptr)) {
        CloseHandle(file);
        out.clear();
        return false;
    }
    CloseHandle(file);
    out.resize(read);
    return true;
}

inline bool TryParseInt(const std::string& value, int& out, int base = 10) {
    int32_t parsed = 0;
    if (!ce::TryParseInt32(value, parsed, base))
        return false;
    out = parsed;
    return true;
}

inline bool TryParseUInt32(const std::string& value, uint32_t& out, int base = 10) {
    return ce::TryParseUInt32(value, out, base);
}

// Validate a config sample_rate string at load time. Accepts the "default"
// sentinel (or empty) and any positive integer; anything else (a hand-edited
// typo such as "48kHz", a negative value, etc.) is logged once and normalized to
// "default" so it can never reach - and crash - encoder init downstream. This is
// the boundary defense; ce::audio::ParseSampleRateOr is the defense-in-depth at
// the parse sites.
inline std::string NormalizeSampleRate(const std::string& raw, const char* section) {
    if (raw.empty() || raw == "default") {
        return raw;
    }
    // Strict: the entire (already-trimmed) value must be a positive integer. Kept
    // self-contained so common/ does not depend on mediaengine; mirrors the parse
    // semantics of ce::audio::ParseSampleRateOr.
    errno = 0;
    char* end = nullptr;
    const long parsed = std::strtol(raw.c_str(), &end, 10);
    if (end != raw.c_str() && end != nullptr && *end == '\0' && errno != ERANGE && parsed > 0 && parsed <= INT_MAX) {
        return raw;  // valid positive integer
    }
    ReportConfigDiagnostic(ConfigDiagnosticKind::kInvalidValue, section ? section : "", "sample_rate",
                           "'" + raw + "' is invalid; using the default sample rate");
    LogWarn("[Config] Invalid sample_rate \"%s\" in [%s]; falling back to default (48000)", raw.c_str(), section);
    return "default";
}
