/*
 * ngx_ota=off, applied to the game's own Streamline runtime.
 *
 * Refusing the `nvngx_update.exe` launch stops NEW downloads. It does nothing
 * about downloads that already happened: Streamline's default
 * `Preferences::flags` carry `eAllowOTA | eLoadDownloadedPlugins`, and with
 * those set the runtime discovers plugins under
 * %ProgramData%\NVIDIA\NGX\models\sl_*_0\versions\... and arbitrates them
 * against the game's own set by version. Session 20260918_162809 is what that
 * costs: Alan Wake 2 resolved its `sl.common` core to
 * `...\sl_common_0\versions\134656\files\1B0_E658703.dll` rather than to either
 * its own folder or the configured `streamline_dll_path`, and CE then correctly
 * refused all six sl.* redirects rather than build a version-mixed stack. The
 * user's configured runtime never loaded and nothing failed loudly.
 *
 * Clearing those two bits in the Preferences the game passes to `slInit` is the
 * only point where that decision can still be influenced from outside the game -
 * and for a title that initialises Streamline during its own startup, CE is not
 * there yet when it happens. Session 20260918_230525: CE's DllMain at
 * 23:05:31.388, this route installed at 23:05:31.549, and `sl.common` - which
 * loads from inside slInit - never observed loading at all, only found by the
 * already-loaded module scan. The route is kept because it costs nothing when it
 * misses and a game that initialises Streamline on demand later would still be
 * caught, but it must not be described as something ngx_ota=off delivers.
 *
 * Three guards make this safe rather than merely effective:
 *
 *   1. Generation. `slInit` has a different signature in Streamline 1.x
 *      (`bool(const Preferences&, int)`) than in 2.x
 *      (`sl::Result(const Preferences&, uint64_t)`), and a different Preferences
 *      layout behind it. Only 2.x is hooked.
 *   2. Struct identity. `sl::Preferences` derives from `BaseStructure`, which
 *      carries the struct's own GUID and version. CE compares both against the
 *      SDK header it was compiled with and forwards the call untouched unless
 *      they match, so a runtime whose layout has moved is never reinterpreted.
 *   3. Copy, never mutate. The game owns the struct it passed by const
 *      reference. CE forwards a modified COPY; the game's own memory is never
 *      written.
 *
 * Any failure of those guards means the call is forwarded exactly as it
 * arrived, which is the same outcome as not hooking at all.
 */

#include "streamline_ota_preferences.h"

#include <atomic>

#include "hook/runtime/hook_common.h"
#include "hook/runtime/hook_diag_isolate.h"
#include "common/graphics/ngx_ota_policy.h"
#include "hook/ngx/ngx_ota_runtime.h"
#include "streamline_api_generation.h"
#include "streamline_hook_internal.h"
#include "streamline_interposer_takeover.h"

// Streamline ships x64 only, and so does its SDK header set. The x86 hook DLL
// gets the no-op definition at the bottom of this file.
#if defined(_M_X64) || defined(__x86_64__)
#include "sl.h"
#include "sl_core_types.h"
#endif

namespace ce::streamline_ota {

#if defined(_M_X64) || defined(__x86_64__)

namespace {

using PFN_slInit2x = sl::Result (*)(const sl::Preferences&, uint64_t);

std::atomic<void*> g_OriginalSlInit{nullptr};
void* s_DynamicOriginalSlInit = nullptr;
std::atomic<bool> g_Registered{false};
std::atomic<uint32_t> g_AppliedCount{0};
std::atomic<uint32_t> g_EntryCount{0};

// True when the incoming struct is the `sl::Preferences` this translation unit
// was compiled against. `BaseStructure` places `structType` and `structVersion`
// at fixed offsets that have not moved across the 2.x line, which is exactly why
// they are usable as the identity check for everything that follows them.
bool IsKnownPreferencesLayout(const sl::Preferences& preferences) {
    return preferences.structType == sl::Preferences::s_structType &&
           preferences.structVersion >= sl::kStructVersion1;
}

sl::Result ForwardWithPolicy(PFN_slInit2x original, const sl::Preferences& preferences, uint64_t sdkVersion) {
    // Recorded before anything can return early. "Did the call reach CE at all"
    // is the question every other outcome is interpreted against, and the
    // previous version could not answer it because it only logged on success.
    const uint32_t entry = g_EntryCount.fetch_add(1, std::memory_order_relaxed);

    if (!original) {
        // No original means CE has nothing to forward to; failing the call would
        // take the game's Streamline down with it.
        HookLogImportant("NGX OTA: slInit reached CE with no original to forward to - refusing to break the runtime");
        return sl::Result::eErrorNotInitialized;
    }

    const uint8_t mode = ce::ngx_ota::CurrentMode();
    const bool wantsClear = ce::ngx_ota::ShouldClearStreamlineOtaPreferences(mode);
    const bool knownLayout = IsKnownPreferencesLayout(preferences);

    if (!wantsClear || !knownLayout) {
        if (entry < 4) {
            HookLogImportant(
                "NGX OTA: slInit observed (entry #%u) but left untouched - ngx_ota=%s, Preferences layout %s",
                entry + 1, ce::ngx_ota::ModeName(mode),
                knownLayout ? "recognized" : "NOT recognized (struct identity differs from the compiled SDK)");
        }
        return original(preferences, sdkVersion);
    }

    // SL_ENUM_OPERATORS_64 declares operator| as a plain inline, so the mask is
    // built from the underlying values rather than from the enum operators.
    constexpr uint64_t kOtaBits = static_cast<uint64_t>(sl::PreferenceFlags::eAllowOTA) |
                                  static_cast<uint64_t>(sl::PreferenceFlags::eLoadDownloadedPlugins);
    const auto incoming = static_cast<uint64_t>(preferences.flags);
    const auto cleared = incoming & ~kOtaBits;
    if (cleared == incoming) {
        if (entry < 4) {
            HookLogImportant(
                "NGX OTA: slInit observed (entry #%u) with OTA already disabled by the game (flags=0x%016llX) - "
                "nothing to clear",
                entry + 1, static_cast<unsigned long long>(incoming));
        }
        return original(preferences, sdkVersion);
    }

    sl::Preferences adjusted = preferences;
    adjusted.flags = static_cast<sl::PreferenceFlags>(cleared);

    const uint32_t index = g_AppliedCount.fetch_add(1, std::memory_order_relaxed);
    if (index < 4) {
        HookLogImportant(
            "NGX OTA: ngx_ota=off - cleared eAllowOTA|eLoadDownloadedPlugins from the game's slInit preferences "
            "(0x%016llX -> 0x%016llX) so the runtime loads its own plugin set instead of the driver's OTA copies "
            "under %%ProgramData%%\\NVIDIA\\NGX\\models",
            static_cast<unsigned long long>(incoming), static_cast<unsigned long long>(cleared));
    }
    return original(adjusted, sdkVersion);
}

sl::Result Hooked_slInit(const sl::Preferences& preferences, uint64_t sdkVersion) {
    auto original = reinterpret_cast<PFN_slInit2x>(g_OriginalSlInit.load(std::memory_order_acquire));
    if (!original) {
        if (void* dynamicOriginal = s_DynamicOriginalSlInit) {
            g_OriginalSlInit.store(dynamicOriginal, std::memory_order_release);
            original = reinterpret_cast<PFN_slInit2x>(dynamicOriginal);
        }
    }
    return ForwardWithPolicy(original, preferences, sdkVersion);
}

}  // namespace

uint64_t ForwardSlInit2x(void* target, const void* preferences, uint64_t sdkVersion) {
    return static_cast<uint64_t>(ForwardWithPolicy(reinterpret_cast<PFN_slInit2x>(target),
                                                   *static_cast<const sl::Preferences*>(preferences), sdkVersion));
}

void InstallSlInitRouteIfConfigured() {
    // Delayed loads and the monitor retry this entry point, so isolation belongs here too.
    if (ce::hook_diag_isolate::SkipStreamlineNgxHooks()) {
        return;
    }
    // Nothing to install when no profile asks for it.
    if (!ce::ngx_ota::ShouldClearStreamlineOtaPreferences(ce::ngx_ota::CurrentMode())) {
        return;
    }
    if (g_Registered.load(std::memory_order_acquire)) {
        return;
    }

    // 1.x `slInit` takes an `int` where 2.x takes a `uint64_t`, and its
    // Preferences layout predates the struct-identity check this relies on.
    // There is no safe way to reach into it, so it is left alone. Unknown means
    // the interposer is not mapped yet - a later call retries.
    if (ce::streamline_api::LiveGenerationFromLoadedInterposer() != ce::streamline_api::Generation::V2) {
        return;
    }
    if (g_Registered.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    // Resolve the original BEFORE any slot is repointed, so a call that reaches
    // a patched slot always finds something to forward to.
    if (HMODULE interposer =
            ce::streamline_interposer_takeover::ActiveInterposerOr(GetModuleHandleA("sl.interposer.dll"))) {
        FARPROC selected = ce::streamline_interposer_takeover::ResolvePendingTakeoverExport(interposer, "slInit");
        if (!selected) selected = GetProcAddress(interposer, "slInit");
        if (void* original = reinterpret_cast<void*>(selected)) {
            g_OriginalSlInit.store(original, std::memory_order_release);
        }
    }

    // Two routes, because a game can reach `slInit` either way and this one has
    // no second chance. A title that links sl.interposer statically - Alan Wake 2
    // does - calls through its own import table, which only PatchIATAllModules
    // reaches; the dynamic route covers a GetProcAddress lookup, including from
    // modules that load later.
    void* originalFromIat = nullptr;
    // The takeover's ownership checks require the gate itself in each slot.
    // It applies this policy to its selected 2.x target; stacking Hooked_slInit
    // here would make CE reject its own import before the override can load.
    const bool takeoverGated = ce::streamline_interposer_takeover::IsTakeoverArmed();
    const bool patchedIat = !takeoverGated &&
        IATHook::PatchIATAllModules("sl.interposer.dll", "slInit",
                                    reinterpret_cast<void*>(&Hooked_slInit), &originalFromIat);
    if (patchedIat && originalFromIat) {
        g_OriginalSlInit.store(originalFromIat, std::memory_order_release);
    }
    s_DynamicOriginalSlInit = g_OriginalSlInit.load(std::memory_order_acquire);
    IATHook::RegisterDynamicHookFiltered("slInit", reinterpret_cast<void*>(&Hooked_slInit),
                                         &s_DynamicOriginalSlInit,
                                         IsStreamlineCoreDynamicHookModule);

    HookLogImportant(
        "NGX OTA: installed the 2.x slInit route for ngx_ota=off "
        "(IAT patched=%d, takeover gate retained=%d, original=%p) so Streamline's OTA "
        "preference bits can be cleared before the runtime picks its plugin set",
        patchedIat ? 1 : 0, takeoverGated ? 1 : 0, g_OriginalSlInit.load(std::memory_order_acquire));
}

bool WasSlInitObserved() {
    return g_EntryCount.load(std::memory_order_acquire) != 0;
}

bool WasSlInitRouteInstalled() {
    return g_Registered.load(std::memory_order_acquire);
}

void RetargetOriginalSlInit(void* replacementSlInit) {
    if (!replacementSlInit) {
        return;
    }
    // The registry's baseline is immutable once populated; only the atomic
    // forwarding target changes during takeover. Concurrent lookups keep a valid thunk.
    g_OriginalSlInit.store(replacementSlInit, std::memory_order_release);
}

#else

void InstallSlInitRouteIfConfigured() {
    // No Streamline on x86, so there is no slInit to route.
}

bool WasSlInitObserved() {
    return false;
}

bool WasSlInitRouteInstalled() {
    return false;
}

void RetargetOriginalSlInit(void*) {}

uint64_t ForwardSlInit2x(void*, const void*, uint64_t) { return 0x80004005u; }

#endif

}  // namespace ce::streamline_ota
