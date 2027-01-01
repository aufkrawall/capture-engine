#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>

#include "hook_diag_isolate_policy.h"

namespace ce::hook_diag_isolate {

struct DiagnosticState {
    uint32_t mask = kNone;
    uint32_t unknownTokenCount = 0;
    uint32_t malformedLineCount = 0;
    char firstUnknownToken[48] = {};
    char source[32] = {};
};

inline std::atomic<uint32_t> g_ActiveMask{kNone};
inline DiagnosticState g_DiagnosticState{};

namespace detail {

inline bool ReadSmallFileUtf8(const wchar_t* path, char* outBuffer, size_t outCapacity, size_t& outLength) {
    outLength = 0;
    if (!path || path[0] == L'\0' || !outBuffer || outCapacity < 2) {
        return false;
    }
    // Loader-lock-safe Win32 file read: avoids CRT/std::filesystem in DllMain.
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD bytesRead = 0;
    const BOOL ok = ReadFile(file, outBuffer, static_cast<DWORD>(outCapacity - 1), &bytesRead, nullptr);
    CloseHandle(file);
    if (!ok || bytesRead == 0) {
        return false;
    }
    outBuffer[bytesRead] = '\0';
    outLength = bytesRead;
    return true;
}

inline bool BuildWidePathFromAcpDir(const char* acpDir, const wchar_t* suffix, wchar_t* outPath, size_t outCapacity) {
    if (!acpDir || acpDir[0] == '\0' || !suffix || !outPath || outCapacity == 0) {
        return false;
    }
    const int dirLen = MultiByteToWideChar(CP_ACP, 0, acpDir, -1, outPath, static_cast<int>(outCapacity));
    if (dirLen <= 1) {
        return false;
    }
    const size_t used = static_cast<size_t>(dirLen - 1);
    const size_t suffixLen = wcslen(suffix);
    if (used + suffixLen + 1 > outCapacity) {
        return false;
    }
    std::memcpy(outPath + used, suffix, (suffixLen + 1) * sizeof(wchar_t));
    return true;
}

inline bool BuildWidePathFromWideDir(const wchar_t* dir, const wchar_t* suffix, wchar_t* outPath, size_t outCapacity) {
    if (!dir || dir[0] == L'\0' || !suffix || !outPath || outCapacity == 0) {
        return false;
    }
    const size_t dirLen = wcslen(dir);
    const size_t suffixLen = wcslen(suffix);
    if (dirLen + suffixLen + 1 > outCapacity) {
        return false;
    }
    std::memcpy(outPath, dir, dirLen * sizeof(wchar_t));
    std::memcpy(outPath + dirLen, suffix, (suffixLen + 1) * sizeof(wchar_t));
    return true;
}

inline void StoreState(const ParseResult& parsed, const char* sourceLabel) {
    g_DiagnosticState = {};
    g_DiagnosticState.mask = parsed.mask;
    g_DiagnosticState.unknownTokenCount = parsed.unknownTokenCount;
    g_DiagnosticState.malformedLineCount = parsed.malformedLineCount;
    std::memcpy(g_DiagnosticState.firstUnknownToken, parsed.firstUnknownToken,
                sizeof(g_DiagnosticState.firstUnknownToken));
    if (sourceLabel) {
        std::snprintf(g_DiagnosticState.source, sizeof(g_DiagnosticState.source), "%s", sourceLabel);
    }
    g_ActiveMask.store(parsed.mask, std::memory_order_release);
}

}  // namespace detail

// Reads opt-in diagnostic hook-isolation flags once during DllMain attach.
// When neither CE_HOOK_ISOLATE nor hook_diag_isolate.txt is present, does
// nothing further and leaves a single relaxed-atomic zero check for callers.
inline void Initialize(const wchar_t* moduleDir, const char* sessionLogsDir, const char* processName) {
    const std::string_view proc = processName ? std::string_view(processName) : std::string_view();

    char buffer[4096] = {};
    const DWORD envLen = GetEnvironmentVariableA(kEnvVarName, buffer, static_cast<DWORD>(sizeof(buffer)));
    if (envLen > 0 && envLen < sizeof(buffer)) {
        const ParseResult parsed = ParseSpecification(std::string_view(buffer, envLen), proc);
        detail::StoreState(parsed, kEnvVarName);
        return;
    }

    wchar_t candidatePath[MAX_PATH * 2] = {};
    size_t readLen = 0;

    if (detail::BuildWidePathFromAcpDir(sessionLogsDir, L"\\hook_diag_isolate.txt", candidatePath,
                                        _countof(candidatePath)) &&
        detail::ReadSmallFileUtf8(candidatePath, buffer, sizeof(buffer), readLen)) {
        const ParseResult parsed = ParseSpecification(std::string_view(buffer, readLen), proc);
        detail::StoreState(parsed, "session/hook_diag_isolate.txt");
        return;
    }

    if (detail::BuildWidePathFromAcpDir(sessionLogsDir, L"\\..\\hook_diag_isolate.txt", candidatePath,
                                        _countof(candidatePath)) &&
        detail::ReadSmallFileUtf8(candidatePath, buffer, sizeof(buffer), readLen)) {
        const ParseResult parsed = ParseSpecification(std::string_view(buffer, readLen), proc);
        detail::StoreState(parsed, "logs/hook_diag_isolate.txt");
        return;
    }

    if (detail::BuildWidePathFromWideDir(moduleDir, L"\\hook_diag_isolate.txt", candidatePath,
                                         _countof(candidatePath)) &&
        detail::ReadSmallFileUtf8(candidatePath, buffer, sizeof(buffer), readLen)) {
        const ParseResult parsed = ParseSpecification(std::string_view(buffer, readLen), proc);
        detail::StoreState(parsed, "install/hook_diag_isolate.txt");
        return;
    }

    detail::StoreState(ParseResult{}, nullptr);
}

inline uint32_t Mask() {
    return g_ActiveMask.load(std::memory_order_relaxed);
}

inline bool IsActive() {
    return Mask() != kNone;
}

inline bool SkipPrimaryExeIat() {
    return (Mask() & kSkipPrimaryExeIat) != 0;
}

inline bool SkipFatalHooks() {
    return (Mask() & kSkipFatalHooks) != 0;
}

inline bool SkipLdrLoadDllHook() {
    return (Mask() & kSkipLdrLoadDllHook) != 0;
}

inline bool SkipStreamlineNgxHooks() {
    return (Mask() & kSkipStreamlineNgxHooks) != 0;
}

inline bool SkipOpenGLHooks() {
    return (Mask() & kSkipOpenGLHooks) != 0;
}

inline bool SkipCrashHandler() {
    return (Mask() & kSkipCrashHandler) != 0;
}

inline bool ForceDormant() {
    return (Mask() & kForceDormant) != 0;
}

inline const DiagnosticState& State() {
    return g_DiagnosticState;
}

inline void SetMaskForTesting(uint32_t mask) {
    g_DiagnosticState = {};
    g_DiagnosticState.mask = mask;
    g_ActiveMask.store(mask, std::memory_order_release);
}

}  // namespace ce::hook_diag_isolate
