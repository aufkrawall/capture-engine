#pragma once

#include <cstddef>
#include <cstring>

#include "hook/overlay/overlay_compat_detail/caller_verdict_cache.h"
#include "hook/overlay/overlay_compat_detail/module_address_cache.h"
#include "hook/overlay/overlay_compat_detail/module_table.h"

// Fast, loader-lock-free classification of callers for third-party overlay
// capture exclusion across all hooked graphics APIs (D3D12, D3D11, D3D10,
// D3D9, D3D8, DirectDraw, OpenGL, Vulkan).
//
// Deliberately excludes frame-generation runtimes (Streamline, FidelityFX,
// XeFG, Smooth Motion), CaptureEngine's own modules, and mid-frame upscaler
// bridges (OptiScaler) so mid-frame upscaling or FG work never triggers an
// early incomplete-frame snapshot.

namespace ce::overlay_compat {

namespace detail {

template <typename CharT>
inline bool IsCaptureEngineOwnModulePath(const CharT* path) {
    if (!path || !*path) {
        return false;
    }
    const CharT* base = ExtractModuleBaseName(path);
    static constexpr CharT kCaptureHook[] = {'c', 'a', 'p', 't', 'u', 'r', 'e', '_', 'h', 'o', 'o', 'k', 0};
    static constexpr CharT kVkLayerCe[] = {'v', 'k', '_', 'l', 'a', 'y', 'e', 'r', '_', 'c', 'e', 0};
    return ContainsInsensitive(base, kCaptureHook) || ContainsInsensitive(base, kVkLayerCe);
}

template <typename CharT>
inline bool IsMidFrameUpscalerProxyPath(const CharT* path) {
    if (!path || !*path) {
        return false;
    }
    const CharT* base = ExtractModuleBaseName(path);
    static constexpr CharT kOptiScaler[] = {'o', 'p', 't', 'i', 's', 'c', 'a', 'l', 'e', 'r', 0};
    return ContainsInsensitive(base, kOptiScaler);
}

}  // namespace detail

inline bool IsThirdPartyOverlayModuleForCaptureExclusion(const char* path) {
    if (!path || !*path) {
        return false;
    }
    if (detail::IsCaptureEngineOwnModulePath(path) || detail::IsMidFrameUpscalerProxyPath(path) ||
        IsFrameGenerationRuntimeModulePath(path) || IsStreamlineFrameGenerationModulePath(path) ||
        IsPresentInterposerModulePath(path)) {
        return false;
    }
    if (IsVerifiedUbisoftOverlayModulePath(path) || IsReShadeAddonModulePath(path)) {
        return true;
    }
    const char* baseName = ExtractModuleBaseName(path);
    static constexpr const char* kCaptureExclusionOverlayTokens[] = {
        "rtsshooks",
        "rtssvklayer",
        "gameoverlayrenderer",
        "steamoverlayvulkanlayer",
        "discord_hook",
        "discordhook",
        "socialclub",
        "eosovh",
        "eossdk_win64_shipping",
        "eossdk-win64-shipping",
        "eosoverlayvklayer",
        "nvspcap",
        "nvoverlay",
        "owclient",
        "ow-graphics-hook",
        "igo64",
        "igo32",
        "specialk",
        "reshade",
        "fraps",
        "fpsmon",
        "bdcam",
        "mangohud",
        "playclaw",
        "dxtory",
        "overlayvulkanlayer",
    };
    for (const char* token : kCaptureExclusionOverlayTokens) {
        if (detail::ContainsInsensitive(baseName, token)) {
            return true;
        }
    }
    return IsIdentifiedThirdPartyOverlayModulePath(path);
}

inline bool IsThirdPartyOverlayModuleForCaptureExclusion(const wchar_t* path) {
    if (!path || !*path) {
        return false;
    }
    if (detail::IsCaptureEngineOwnModulePath(path) || detail::IsMidFrameUpscalerProxyPath(path) ||
        IsFrameGenerationRuntimeModulePath(path) || IsStreamlineFrameGenerationModulePath(path) ||
        IsPresentInterposerModulePath(path)) {
        return false;
    }
    if (IsVerifiedUbisoftOverlayModulePath(path) || IsReShadeAddonModulePath(path)) {
        return true;
    }
    const wchar_t* baseName = ExtractModuleBaseName(path);
    static constexpr const wchar_t* kCaptureExclusionOverlayTokens[] = {
        L"rtsshooks",
        L"rtssvklayer",
        L"gameoverlayrenderer",
        L"steamoverlayvulkanlayer",
        L"discord_hook",
        L"discordhook",
        L"socialclub",
        L"eosovh",
        L"eossdk_win64_shipping",
        L"eossdk-win64-shipping",
        L"eosoverlayvklayer",
        L"nvspcap",
        L"nvoverlay",
        L"owclient",
        L"ow-graphics-hook",
        L"igo64",
        L"igo32",
        L"specialk",
        L"reshade",
        L"fraps",
        L"fpsmon",
        L"bdcam",
        L"mangohud",
        L"playclaw",
        L"dxtory",
        L"overlayvulkanlayer",
    };
    for (const wchar_t* token : kCaptureExclusionOverlayTokens) {
        if (detail::ContainsInsensitive(baseName, token)) {
            return true;
        }
    }
    return IsIdentifiedThirdPartyOverlayModulePath(path);
}

struct CaptureExclusionCallerVerdict {
    bool isThirdPartyOverlay = false;
};

namespace detail {

struct SharedCaptureExclusionCache {
    struct Entry {
        const void* address = nullptr;
        std::uint64_t unloadGeneration = 0;
        std::uint64_t overlayListGeneration = 0;
        CaptureExclusionCallerVerdict verdict{};
    };

    static constexpr std::size_t kCapacity = 32;
    SRWLOCK lock = SRWLOCK_INIT;
    Entry entries[kCapacity] = {};
    std::size_t next = 0;
};

inline SharedCaptureExclusionCache& GetCaptureExclusionCache() {
    static SharedCaptureExclusionCache s_cache;
    return s_cache;
}

}  // namespace detail

// Hot-path caller classification: process-wide SRWLOCK-cached when unload
// notifications are enabled (`module_address_cache::IsEnabled()`), loader-backed
// otherwise. Uses zero per-thread TLS so capture_hook DLLs stay under the 16 KiB
// TLS template ceiling.
inline CaptureExclusionCallerVerdict ClassifyCallerForCaptureExclusion(const void* codeAddress) {
    CaptureExclusionCallerVerdict resolved{};
    if (!codeAddress) {
        return resolved;
    }

    const bool cacheable = module_address_cache::IsEnabled();
    const std::uint64_t unloadGen = cacheable ? module_address_cache::UnloadGeneration() : 0;
    const std::uint64_t listGen = IdentifiedOverlayPathRefreshSequence().load(std::memory_order_acquire);

    auto& cache = detail::GetCaptureExclusionCache();
    if (cacheable) {
        AcquireSRWLockShared(&cache.lock);
        for (const auto& entry : cache.entries) {
            if (entry.address == codeAddress && entry.unloadGeneration == unloadGen &&
                entry.overlayListGeneration == listGen) {
                resolved = entry.verdict;
                ReleaseSRWLockShared(&cache.lock);
                return resolved;
            }
        }
        ReleaseSRWLockShared(&cache.lock);
    }

    char modulePath[MAX_PATH] = {};
    bool hasPath = false;
    if (!module_address_cache::Lookup(codeAddress, nullptr, modulePath, sizeof(modulePath), &hasPath)) {
        return resolved;
    }
    if (hasPath) {
        resolved.isThirdPartyOverlay = IsThirdPartyOverlayModuleForCaptureExclusion(modulePath);
    }

    if (cacheable) {
        AcquireSRWLockExclusive(&cache.lock);
        auto& slot = cache.entries[cache.next];
        cache.next = (cache.next + 1) % detail::SharedCaptureExclusionCache::kCapacity;
        slot.address = codeAddress;
        slot.unloadGeneration = unloadGen;
        slot.overlayListGeneration = listGen;
        slot.verdict = resolved;
        ReleaseSRWLockExclusive(&cache.lock);
    }
    return resolved;
}

inline bool IsThirdPartyOverlayCallerForCaptureExclusion(const void* codeAddress, char* pathOut = nullptr,
                                                         size_t pathOutSize = 0) {
    const CaptureExclusionCallerVerdict verdict = ClassifyCallerForCaptureExclusion(codeAddress);
    if (pathOut && pathOutSize > 0) {
        pathOut[0] = '\0';
        if (verdict.isThirdPartyOverlay && codeAddress) {
            bool hasPath = false;
            module_address_cache::Lookup(codeAddress, nullptr, pathOut, pathOutSize, &hasPath);
            if (!hasPath) {
                pathOut[0] = '\0';
            }
        }
    }
    return verdict.isThirdPartyOverlay;
}

}  // namespace ce::overlay_compat
