#pragma once

#include <windows.h>

#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <mutex>

#include "hook/runtime/window_text_safe.h"
#include "module_address_cache.h"

// Tracked third-party overlay module table and loader-free detection state.

namespace ce::overlay_compat {

namespace detail {

inline uint32_t ToLowerAscii(char ch) {
    return static_cast<uint32_t>(std::tolower(static_cast<unsigned char>(ch)));
}

inline uint32_t ToLowerAscii(wchar_t ch) {
    return static_cast<uint32_t>(std::towlower(ch));
}

template <typename CharT>
inline bool ContainsInsensitive(const CharT* haystack, const CharT* needle) {
    if (!haystack || !needle || !*haystack || !*needle) {
        return false;
    }

    for (const CharT* cursor = haystack; *cursor; ++cursor) {
        const CharT* lhs = cursor;
        const CharT* rhs = needle;
        while (*lhs && *rhs && ToLowerAscii(*lhs) == ToLowerAscii(*rhs)) {
            ++lhs;
            ++rhs;
        }
        if (!*rhs) {
            return true;
        }
    }

    return false;
}

// Case-insensitive (ASCII) full-string equality. Locale-independent and deterministic so it
// is safe to call under the loader lock (DLL load/unload notifications) and from unit tests.
template <typename CharA, typename CharB>
inline bool EqualsInsensitive(const CharA* a, const CharB* b) {
    if (!a || !b) {
        return false;
    }
    while (*a && *b) {
        if (ToLowerAscii(*a) != ToLowerAscii(*b)) {
            return false;
        }
        ++a;
        ++b;
    }
    return !*a && !*b;  // both reached the terminator
}

// Returns the base-name portion of a module path/name (after the last '\\' or '/'). Never
// touches the loader; safe under the loader lock.
inline const char* ExtractBaseName(const char* pathOrName) {
    if (!pathOrName) {
        return pathOrName;
    }
    const char* base = pathOrName;
    for (const char* cursor = pathOrName; *cursor; ++cursor) {
        if (*cursor == '\\' || *cursor == '/') {
            base = cursor + 1;
        }
    }
    return base;
}

struct AuxiliaryProcessWindowSearchContext;
BOOL CALLBACK FindAuxiliaryProcessWindowProc(HWND hwnd, LPARAM lParam);

}  // namespace detail

// Identity scans publish both narrow and wide hashes so generic proxy names in
// non-ASCII install paths are classified consistently by A/W module callers.
inline constexpr size_t kIdentifiedOverlayPathSlotCount = 32;

inline std::atomic<uint64_t> (*IdentifiedOverlayPathHashBanks())[kIdentifiedOverlayPathSlotCount] {
    static std::atomic<uint64_t> hashes[2][kIdentifiedOverlayPathSlotCount] = {};
    return hashes;
}

inline std::atomic<uint32_t>& ActiveIdentifiedOverlayPathHashBank() {
    static std::atomic<uint32_t> bank{0};
    return bank;
}

inline std::atomic<uint64_t>& IdentifiedOverlayPathRefreshSequence() {
    static std::atomic<uint64_t> sequence{0};
    return sequence;
}

enum class OverlayPathIdentity : uint8_t { kGraphicsProxy, kUbisoft };

template <typename CharT>
inline uint64_t HashOverlayModulePathInsensitive(const CharT* path, OverlayPathIdentity identity) {
    if (!path || !*path)
        return 0;
    uint64_t hash = 1469598103934665603ull ^ static_cast<uint64_t>(identity);
    for (; *path; ++path) {
        hash ^= static_cast<uint64_t>(detail::ToLowerAscii(*path));
        hash *= 1099511628211ull;
    }
    return hash ? hash : 1;
}

template <typename CharT>
inline bool IsIdentifiedThirdPartyOverlayModulePath(
    const CharT* path, OverlayPathIdentity identity = OverlayPathIdentity::kGraphicsProxy) {
    const uint64_t hash = HashOverlayModulePathInsensitive(path, identity);
    if (!hash)
        return false;
    for (;;) {
        const uint64_t sequenceBefore = IdentifiedOverlayPathRefreshSequence().load(std::memory_order_acquire);
        const uint32_t bank = ActiveIdentifiedOverlayPathHashBank().load(std::memory_order_acquire);
        auto* hashes = IdentifiedOverlayPathHashBanks()[bank];
        bool found = false;
        for (size_t i = 0; i < kIdentifiedOverlayPathSlotCount; ++i) {
            if (hashes[i].load(std::memory_order_acquire) == hash) {
                found = true;
                break;
            }
        }
        const uint64_t sequenceAfter = IdentifiedOverlayPathRefreshSequence().load(std::memory_order_acquire);
        if (sequenceBefore == sequenceAfter)
            return found;
    }
}

inline void ResetIdentifiedThirdPartyOverlayModulePaths() {
    auto* banks = IdentifiedOverlayPathHashBanks();
    for (size_t bank = 0; bank < 2; ++bank) {
        for (size_t i = 0; i < kIdentifiedOverlayPathSlotCount; ++i)
            banks[bank][i].store(0, std::memory_order_release);
    }
    ActiveIdentifiedOverlayPathHashBank().store(0, std::memory_order_release);
    IdentifiedOverlayPathRefreshSequence().store(0, std::memory_order_release);
}

template <typename CharT>
inline bool PublishIdentifiedThirdPartyOverlayModulePathToBank(
    const CharT* path, uint32_t bank, OverlayPathIdentity identity = OverlayPathIdentity::kGraphicsProxy) {
    const uint64_t hash = HashOverlayModulePathInsensitive(path, identity);
    if (!hash || bank > 1)
        return false;
    auto* hashes = IdentifiedOverlayPathHashBanks()[bank];
    for (size_t i = 0; i < kIdentifiedOverlayPathSlotCount; ++i) {
        uint64_t expected = 0;
        if (hashes[i].load(std::memory_order_acquire) == hash ||
            hashes[i].compare_exchange_strong(expected, hash, std::memory_order_acq_rel))
            return true;
    }
    return false;
}

inline uint32_t BeginIdentifiedThirdPartyOverlayModulePathRefresh() {
    uint64_t sequence = IdentifiedOverlayPathRefreshSequence().load(std::memory_order_acquire);
    for (;;) {
        while ((sequence & 1u) != 0) {
            YieldProcessor();
            sequence = IdentifiedOverlayPathRefreshSequence().load(std::memory_order_acquire);
        }
        if (IdentifiedOverlayPathRefreshSequence().compare_exchange_weak(
                sequence, sequence + 1, std::memory_order_acq_rel, std::memory_order_acquire))
            break;
    }
    const uint32_t bank = 1u - ActiveIdentifiedOverlayPathHashBank().load(std::memory_order_acquire);
    auto* hashes = IdentifiedOverlayPathHashBanks()[bank];
    for (size_t i = 0; i < kIdentifiedOverlayPathSlotCount; ++i)
        hashes[i].store(0, std::memory_order_relaxed);
    return bank;
}

inline void CommitIdentifiedThirdPartyOverlayModulePathRefresh(uint32_t bank) {
    if (bank <= 1) {
        ActiveIdentifiedOverlayPathHashBank().store(bank, std::memory_order_release);
        IdentifiedOverlayPathRefreshSequence().fetch_add(1, std::memory_order_release);
    }
}

template <typename CharT>
inline bool PublishIdentifiedThirdPartyOverlayModulePath(const CharT* path) {
    const uint32_t bank = ActiveIdentifiedOverlayPathHashBank().load(std::memory_order_acquire);
    return PublishIdentifiedThirdPartyOverlayModulePathToBank(path, bank);
}

struct AuxiliaryProcessWindowInfo {
    HWND hwnd = nullptr;
    DWORD threadId = 0;
    bool visible = false;
    char className[64] = {};
    char title[256] = {};
};

namespace detail {

struct AuxiliaryProcessWindowSearchContext {
    DWORD processId = 0;
    HWND primaryWindow = nullptr;
    AuxiliaryProcessWindowInfo* info = nullptr;
};

inline BOOL CALLBACK FindAuxiliaryProcessWindowProc(HWND hwnd, LPARAM lParam) {
    auto* context = reinterpret_cast<AuxiliaryProcessWindowSearchContext*>(lParam);
    if (!context) {
        return TRUE;
    }

    DWORD windowProcessId = 0;
    const DWORD windowThreadId = GetWindowThreadProcessId(hwnd, &windowProcessId);
    if (windowProcessId != context->processId) {
        return TRUE;
    }
    if (context->primaryWindow && hwnd == context->primaryWindow) {
        return TRUE;
    }
    if (!IsWindowVisible(hwnd)) {
        return TRUE;
    }

    if (context->info) {
        context->info->hwnd = hwnd;
        context->info->threadId = windowThreadId;
        context->info->visible = true;
        GetClassNameA(hwnd, context->info->className, static_cast<int>(sizeof(context->info->className)));
        // Bounded: reached from the DirectDraw overlay route on the game's own
        // render thread, where an unbounded WM_GETTEXT into a busy UI thread is
        // a present-path stall.
        ce::window_text::ReadWindowTitleBounded(hwnd, context->info->title,
                                                static_cast<int>(sizeof(context->info->title)));
    }
    return FALSE;
}

}  // namespace detail

template <typename CharT>
inline const CharT* ExtractModuleBaseName(const CharT* pathOrName) {
    if (!pathOrName) {
        return pathOrName;
    }
    const CharT* base = pathOrName;
    for (const CharT* cursor = pathOrName; *cursor; ++cursor) {
        if (*cursor == static_cast<CharT>('\\') || *cursor == static_cast<CharT>('/')) {
            base = cursor + 1;
        }
    }
    return base;
}

// Intel XeSS frame generation (XeFG). libxess_fg.dll hands the application a proxy IDXGISwapChain4 and presents
// a native swapchain of its own - generated frames from a background thread on its own queue on non-Intel GPUs -
// and requires the XeLL latency module (libxell.dll). Identified by base name only: the SDK ships the files
// under these names and games and tools install them anywhere.
template <typename CharT>
inline bool IsXeFGFrameGenerationModulePath(const CharT* path) {
    static constexpr CharT kName[] = {'l', 'i', 'b', 'x', 'e', 's', 's', '_', 'f', 'g', '.', 'd', 'l', 'l', 0};
    return path && detail::EqualsInsensitive(ExtractModuleBaseName(path), kName);
}

template <typename CharT>
inline bool IsXeLLModulePath(const CharT* path) {
    static constexpr CharT kName[] = {'l', 'i', 'b', 'x', 'e', 'l', 'l', '.', 'd', 'l', 'l', 0};
    return path && detail::EqualsInsensitive(ExtractModuleBaseName(path), kName);
}

// The XeSS upscaler (D3D12 and D3D11 builds); not a frame generator, but part of the same runtime family.
template <typename CharT>
inline bool IsXeSSUpscalerModulePath(const CharT* path) {
    static constexpr CharT kName[] = {'l', 'i', 'b', 'x', 'e', 's', 's', '.', 'd', 'l', 'l', 0};
    static constexpr CharT kD3D11Name[] = {'l', 'i', 'b', 'x', 'e', 's', 's', '_', 'd', 'x', '1', '1', '.',
                                           'd', 'l', 'l', 0};
    if (!path) {
        return false;
    }
    const CharT* baseName = ExtractModuleBaseName(path);
    return detail::EqualsInsensitive(baseName, kName) || detail::EqualsInsensitive(baseName, kD3D11Name);
}

inline bool IsFFXFrameGenerationModulePath(const char* path);
inline bool IsFFXFrameGenerationModulePath(const wchar_t* path);
inline bool IsStreamlineFrameGenerationModulePath(const char* path);
inline bool IsStreamlineFrameGenerationModulePath(const wchar_t* path);

// A frame-generation runtime's own module, by its base name, wherever it was installed. A tool that ships
// one does not make it the tool's code: OptiScaler keeps libxess_fg.dll, libxell.dll,
// amd_fidelityfx_framegeneration_dx12.dll, and its own Streamline stack (OptiScaler\streamline\sl.*.dll,
// nvngx_dlssg.dll) in its own "OptiScaler" folder, and the folder name matched the overlay token below -
// so CE skipped those runtime frames as an overlay's in originator walks, misattributing XeFG presents
// (Talos + OptiScaler XeFG, 20261023_183119) and skipping OptiScaler-hosted Streamline DLSS-G presents
// (Alan Wake 2 + OptiScaler DLSS-G/MFG).
template <typename CharT>
inline bool IsFrameGenerationRuntimeModulePath(const CharT* path) {
    if (!path || !*path) {
        return false;
    }
    const CharT* baseName = ExtractModuleBaseName(path);
    return IsXeFGFrameGenerationModulePath(baseName) || IsXeLLModulePath(baseName) ||
           IsXeSSUpscalerModulePath(baseName) || IsFFXFrameGenerationModulePath(baseName) ||
           IsStreamlineFrameGenerationModulePath(baseName);
}

template <typename CharT>
inline bool IsUbisoftOverlayCandidateBaseName(const CharT* baseName) {
    if (!baseName || !*baseName) {
        return false;
    }
    return detail::EqualsInsensitive(baseName, "overlay64.dll") ||
           detail::EqualsInsensitive(baseName, "overlay.dll");
}

template <typename CharT>
inline bool HasUbisoftLauncherPathSegment(const CharT* path) {
    if (!path || !*path) {
        return false;
    }
    static constexpr const char kSegment[] = "Ubisoft Game Launcher";
    constexpr size_t kSegmentLen = sizeof(kSegment) - 1;

    size_t len = 0;
    while (path[len]) {
        ++len;
    }
    if (len < kSegmentLen) {
        return false;
    }

    for (size_t i = 0; i + kSegmentLen <= len; ++i) {
        if (i > 0 && path[i - 1] != '/' && path[i - 1] != '\\') {
            continue;
        }
        if (i + kSegmentLen < len && path[i + kSegmentLen] != '/' && path[i + kSegmentLen] != '\\') {
            continue;
        }
        bool match = true;
        for (size_t j = 0; j < kSegmentLen; ++j) {
            if (detail::ToLowerAscii(path[i + j]) != detail::ToLowerAscii(kSegment[j])) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

template <typename CharT>
inline bool IsVerifiedUbisoftOverlayModulePath(const CharT* path) {
    if (!path || !*path) {
        return false;
    }
    const CharT* baseName = ExtractModuleBaseName(path);
    if (!IsUbisoftOverlayCandidateBaseName(baseName)) {
        return false;
    }
    return HasUbisoftLauncherPathSegment(path) ||
           IsIdentifiedThirdPartyOverlayModulePath(path, OverlayPathIdentity::kUbisoft);
}

template <typename CharT>
inline bool HasSuffixInsensitiveAscii(const CharT* str, const char* suffix) {
    if (!str || !suffix) {
        return false;
    }
    size_t strLen = 0;
    while (str[strLen] != 0) {
        ++strLen;
    }
    size_t suffixLen = 0;
    while (suffix[suffixLen] != '\0') {
        ++suffixLen;
    }
    if (strLen <= suffixLen) {
        return false;
    }
    const size_t offset = strLen - suffixLen;
    for (size_t i = 0; i < suffixLen; ++i) {
        if (detail::ToLowerAscii(str[offset + i]) != detail::ToLowerAscii(suffix[i])) {
            return false;
        }
    }
    return true;
}

// ReShade add-on modules use the standard .addon64 / .addon32 / .addon extensions
// (e.g. relimiter.addon64). Recognizing them by base-name extension keeps CE from
// patching their IAT, intercepting their GetProcAddress / nvapi_QueryInterface /
// slGetFeatureFunction lookups, or mistaking them for game modules, without
// inflating CountLoadedTrackedOverlayModules.
template <typename CharT>
inline bool IsReShadeAddonModulePath(const CharT* path) {
    if (!path || !*path) {
        return false;
    }
    const CharT* baseName = ExtractModuleBaseName(path);
    if (!baseName || !*baseName || baseName[0] == '.') {
        return false;
    }
    return HasSuffixInsensitiveAscii(baseName, ".addon64") ||
           HasSuffixInsensitiveAscii(baseName, ".addon32") ||
           HasSuffixInsensitiveAscii(baseName, ".addon");
}

inline bool IsThirdPartyOverlayModulePath(const char* path) {
    if (IsFrameGenerationRuntimeModulePath(path)) {
        return false;
    }
    if (IsVerifiedUbisoftOverlayModulePath(path) || IsReShadeAddonModulePath(path)) {
        return true;
    }
    static constexpr const char* kOverlayTokens[] = {
        "gameoverlayrenderer",   "discord_hook", "socialclub", "eosovh",    "eossdk_win64_shipping",
        "eossdk-win64-shipping", "nvspcap",      "nvoverlay",  "rtsshooks", "specialk",
        "reshade",               "optiscaler",
    };

    for (const char* token : kOverlayTokens) {
        if (detail::ContainsInsensitive(path, token)) {
            return true;
        }
    }
    return IsIdentifiedThirdPartyOverlayModulePath(path);
}

inline bool IsThirdPartyOverlayModulePath(const wchar_t* path) {
    if (IsFrameGenerationRuntimeModulePath(path)) {
        return false;
    }
    if (IsVerifiedUbisoftOverlayModulePath(path) || IsReShadeAddonModulePath(path)) {
        return true;
    }
    static constexpr const wchar_t* kOverlayTokens[] = {
        L"gameoverlayrenderer",   L"discord_hook", L"socialclub", L"eosovh",    L"eossdk_win64_shipping",
        L"eossdk-win64-shipping", L"nvspcap",      L"nvoverlay",  L"rtsshooks", L"specialk",
        L"reshade",               L"optiscaler",
    };

    for (const wchar_t* token : kOverlayTokens) {
        if (detail::ContainsInsensitive(path, token)) {
            return true;
        }
    }
    return IsIdentifiedThirdPartyOverlayModulePath(path);
}

inline bool IsStartupBlockingOverlayModulePath(const char* path) {
    static constexpr const char* kStartupBlockingOverlayTokens[] = {
        "socialclub",
        "eosovh",
        "eossdk_win64_shipping",
        "eossdk-win64-shipping",
    };

    for (const char* token : kStartupBlockingOverlayTokens) {
        if (detail::ContainsInsensitive(path, token)) {
            return true;
        }
    }
    return false;
}

inline bool IsStartupBlockingOverlayModulePath(const wchar_t* path) {
    static constexpr const wchar_t* kStartupBlockingOverlayTokens[] = {
        L"socialclub",
        L"eosovh",
        L"eossdk_win64_shipping",
        L"eossdk-win64-shipping",
    };

    for (const wchar_t* token : kStartupBlockingOverlayTokens) {
        if (detail::ContainsInsensitive(path, token)) {
            return true;
        }
    }
    return false;
}

inline bool IsDriverDelegatedFFXBackendModulePath(const char* path) {
    return detail::ContainsInsensitive(detail::ExtractBaseName(path), "amdxcffx");
}

inline bool IsFFXFrameGenerationModulePath(const char* path) {
    static constexpr const char* kFFXFrameGenerationTokens[] = {
        "amd_fidelityfx_framegeneration_dx12",
        "amd_fidelityfx_framegeneration_vk",
        // GTA V Enhanced currently uses the generic runtime DLL name while
        // still routing native FSR FG through the FFX API exports.
        "amd_fidelityfx_dx12",
        "amd_fidelityfx_vk",
        "amd_fidelityfx_fg",
        // AMD driver-shipped FidelityFX backend (e.g. amdxcffx64.dll in DriverStore on RDNA 4 / FSR 4),
        // to which the game-shipped loader delegates proxy swapchain creation and presentation.
        "amdxcffx",
        "ffx_frameinterpolation",
        "ffx_framegeneration",
        "fsr3fg",
        "fsr3mod",
    };

    for (const char* token : kFFXFrameGenerationTokens) {
        if (detail::ContainsInsensitive(path, token)) {
            return true;
        }
    }
    return false;
}

inline bool IsStreamlineFrameGenerationModulePath(const char* path) {
    static constexpr const char* kStreamlineFrameGenerationTokens[] = {
        "sl.interposer", "sl.common", "sl.dlss", "sl.dlss_g", "nvngx_dlssg", "nvngx_dlss",
    };

    for (const char* token : kStreamlineFrameGenerationTokens) {
        if (detail::ContainsInsensitive(path, token)) {
            return true;
        }
    }
    return false;
}

inline bool IsStreamlineFrameGenerationModulePath(const wchar_t* path) {
    static constexpr const wchar_t* kStreamlineFrameGenerationTokens[] = {
        L"sl.interposer", L"sl.common", L"sl.dlss", L"sl.dlss_g", L"nvngx_dlssg", L"nvngx_dlss",
    };

    for (const wchar_t* token : kStreamlineFrameGenerationTokens) {
        if (detail::ContainsInsensitive(path, token)) {
            return true;
        }
    }
    return false;
}

inline bool IsFFXFrameGenerationModulePath(const wchar_t* path) {
    static constexpr const wchar_t* kFFXFrameGenerationTokens[] = {
        L"amd_fidelityfx_framegeneration_dx12",
        L"amd_fidelityfx_framegeneration_vk",
        L"amd_fidelityfx_dx12",
        L"amd_fidelityfx_vk",
        L"amd_fidelityfx_fg",
        L"amdxcffx",
        L"ffx_frameinterpolation",
        L"ffx_framegeneration",
        L"fsr3fg",
        L"fsr3mod",
    };

    for (const wchar_t* token : kFFXFrameGenerationTokens) {
        if (detail::ContainsInsensitive(path, token)) {
            return true;
        }
    }
    return false;
}

// A present interposer is not an overlay and not an in-process FG runtime: it replaces DXGI for
// the application. NVIDIA Smooth Motion's NvPresent64 hands the app a proxy IDXGISwapChain of its
// own and keeps a PRIVATE real DXGI swapchain, created on its own command queue, for the
// interpolated output. Both consequences matter to CE: a hook in the dxgi!Present body sees only
// that private chain and never the application's, and compositing into the private chain from the
// application's queue is an unsynchronized write to buffers another queue owns — Strange Brigade
// DX12 + Smooth Motion, session 20260914_102700, removed the device with DXGI_ERROR_ACCESS_DENIED
// on CE's very first overlay ExecuteCommandLists.
inline bool IsPresentInterposerModulePath(const char* path) {
    static constexpr const char* kPresentInterposerTokens[] = {
        "nvpresent64",
        "nvpresent32",
    };

    for (const char* token : kPresentInterposerTokens) {
        if (detail::ContainsInsensitive(path, token)) {
            return true;
        }
    }
    return false;
}

inline bool IsPresentInterposerModulePath(const wchar_t* path) {
    static constexpr const wchar_t* kPresentInterposerTokens[] = {
        L"nvpresent64",
        L"nvpresent32",
    };

    for (const wchar_t* token : kPresentInterposerTokens) {
        if (detail::ContainsInsensitive(path, token)) {
            return true;
        }
    }
    return false;
}


// IsThirdPartyOverlayLoaded() and GetLoadedThirdPartyOverlayModuleName() live in
// overlay_compat_detail/routing_policy.h, which includes this header.

// ---------------------------------------------------------------------------------------
// Third-party overlay detection — LOADER-FREE on the Present hot path.
//
// WHY: GetLoadedThirdPartyOverlayModuleName() is called from DetourPresent on EVERY Present.
// The previous implementation walked the loader (GetModuleHandleA over the list below) and
// only cached the result behind a generation counter that was bumped on *every* DLL load. On
// the Alt+Tab iflip<->composited mode switch the system reloads d3d11.dll (+deps) repeatedly,
// invalidating that cache each time and forcing the next Present to re-walk the loader. For a
// NOT-loaded name (socialclub.dll, discord_hook*, ...) GetModuleHandleA takes the
// expensive LdrGetDllHandleEx + ApiSet-resolution + module-DB-walk path; on x86/WoW64 that
// stalled Present for >2 s and tripped the 2 s GPU TDR (DXGI_ERROR_DEVICE_HUNG), killing the
// overlay. Native x64 ran the same walk in <=7 ms, so the freeze was x86-only. See the freeze
// dump in installed/captureengine/logs/20260605_231633.
//
// FIX: the Present hot path now does ONLY a single atomic load. The set of loaded overlay
// modules is tracked out-of-band — a one-time seed scan at init plus DLL load/unload
// notifications (NotifyHookModuleLoaded + LdrRegisterDllNotification) — none of which run on
// the Present thread. Detection logic is split into pure, unit-testable matchers.
//
// Unified tracked-module table. Each known module carries the subsets it belongs to, so a
// single cached loaded-set serves every detector. The Present hot path then reads ONLY an
// atomic bitmask + a tiny loop — it NEVER calls the Windows loader. (GetModuleHandleA for a
// NOT-loaded module takes the slow LdrGetDllHandleEx + ApiSet-resolution / loader-snap path;
// on x86 that stalled Present for >2 s and tripped the GPU TDR — see freeze dumps
// logs/20260605_231633 (ApiSet) and logs/20260606_021018 (loader-snap) — both inside a
// per-Present GetModuleHandleA from the present path.)
//
// List order is detection priority: the lowest-index loaded entry in a subset is reported,
// matching the previous in-order walks — Steam wins for `overlay`; socialclub before EOSOVH
// for `startupBlocking`; SocialClubD3D12Renderer before EOSOVH for `startupBlockingRender`.
// Downstream consumers only token-match the Steam entry ("gameoverlayrenderer"); everyone else
// checks for non-null or logs the string, so these exact strings preserve behavior.
struct TrackedOverlayModule {
    const char* name;
    bool overlay;                // GetLoadedThirdPartyOverlayModuleName / IsThirdPartyOverlayLoaded
    bool startupBlocking;        // GetStartupBlockingOverlayModuleName
    bool startupBlockingRender;  // GetStartupBlockingOverlayRenderModuleName
};

// Graphics proxy base names a renamed ReShade, OptiScaler, or Special K copy
// may occupy. Shared between the overlay identity scan (main_overlay_detect.cpp)
// and the third-party DLL preloader (main_thirdparty_load.cpp) so the
// "already loaded" decision uses exactly the same name set as identity
// detection. Pure and loader-free; safe to call under the loader lock and
// from unit tests.
inline bool IsThirdPartyGraphicsProxyCandidateName(const char* baseName) {
    if (!baseName || !*baseName) {
        return false;
    }
    static constexpr const char* candidates[] = {
        "dxgi.dll",      "d3d12.dll",    "d3d11.dll",    "d3d10_1.dll",
        "d3d10.dll",     "d3d9.dll",     "d3d8.dll",     "ddraw.dll",
        "opengl32.dll",  "dinput8.dll",  "dsound.dll",   "xinput1_3.dll",
        "xinput9_1_0.dll", "winmm.dll",  "version.dll",  "wininet.dll",
        "winhttp.dll",   "dbghelp.dll",  "nvngx.dll",    "OptiScaler.dll",
    };
    for (const char* candidate : candidates) {
        if (detail::EqualsInsensitive(baseName, candidate)) {
            return true;
        }
    }
    return false;
}

inline constexpr TrackedOverlayModule kTrackedOverlayModules[] = {
    {"gameoverlayrenderer64.dll", true, false, false},
    {"gameoverlayrenderer.dll", true, false, false},
    {"discord_hook64.dll", true, false, false},
    {"discord_hook.dll", true, false, false},
    {"socialclub.dll", true, true, false},
    {"SocialClubD3D12Renderer.dll", false, false, true},
    // Epic's launcher uses hyphens; retain the previously recognized underscore aliases.
    {"EOSOVH-Win64-Shipping.dll", true, true, true},
    {"EOSOVH-Win32-Shipping.dll", true, true, true},
    {"EOSOVH_Win64_Shipping.dll", true, true, true},
    {"EOSOVH_Win32_Shipping.dll", true, true, true},
    {"nvspcap64.dll", true, false, false},
    {"nvspcap.dll", true, false, false},
    {"nvoverlay.dll", true, false, false},
    {"RTSSHooks64.dll", true, false, false},
    {"RTSSHooks.dll", true, false, false},
    {"ReShade64.dll", true, false, false},
    {"ReShade32.dll", true, false, false},
    {"ReShade.dll", true, false, false},
    {"SpecialK64.dll", true, false, false},
    {"SpecialK32.dll", true, false, false},
    {"SpecialK.dll", true, false, false},
    {"OptiScaler.dll", true, false, false},
    {"OptiScaler.asi", true, false, false},
    {"overlay64.dll", true, false, false},
    {"overlay.dll", true, false, false},
    {"CE.ReShadeProxyIdentity", true, false, false},
    {"CE.SpecialKProxyIdentity", true, false, false},
    {"CE.OptiScalerProxyIdentity", true, false, false},
    // Streamline interposer — NOT an overlay (no subset). Tracked only so SL-loaded checks on
    // the Present hot path can be answered from the cache instead of a per-Present
    // GetModuleHandleA("sl.interposer.dll") that stalls in the loader during the mode switch.
    {"sl.interposer.dll", false, false, false},
    // Intel XeSS frame generation - NOT an overlay either; tracked for the same loader-free presence check.
    {"libxess_fg.dll", false, false, false},
};
inline constexpr size_t kTrackedOverlayModuleCount = sizeof(kTrackedOverlayModules) / sizeof(kTrackedOverlayModules[0]);
static_assert(kTrackedOverlayModuleCount <= 32, "tracked-module loaded-set is a 32-bit mask");

}  // namespace ce::overlay_compat
