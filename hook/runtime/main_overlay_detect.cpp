#include "main_internal.h"
#include "hook_diag_isolate.h"
#include "common/logging/log_meter.h"
#include "common/platform/bounded_diagnostic_history.h"
#include "common/platform/module_enumeration.h"
#include "hook/ngx/flip_metering_bridge.h"
#include "hook/present/present_origin.h"
#include "hook/streamline/streamline_interposer_takeover.h"
#include "hook/xefg/xefg_hook.h"
#include "module_replacement.h"
#include "runtime_override_paths.h"

#include <algorithm>
#include <cstring>
#include <mutex>

static PVOID g_DllNotificationCookie = nullptr;
static std::atomic<bool> g_DllNotificationsActive{false};
static std::atomic<bool> g_OverlayIdentityRefreshNeeded{true};

namespace {

struct UbisoftLoadObservation {
  HMODULE module = nullptr;
  uint64_t pathHash = 0;
  uint64_t order = 0;
};

ce::BoundedDiagnosticHistory<UbisoftLoadObservation, 32> g_UbisoftLoadObservations;

uint64_t ObserveUbisoftCandidateLoad(HMODULE module, const wchar_t* path) {
  const uint64_t order = ce::overlay_compat::ReserveOverlayLoadOrder();
  const auto hash = ce::overlay_compat::HashOverlayModulePathInsensitive(
      path, ce::overlay_compat::OverlayPathIdentity::kUbisoft);
  g_UbisoftLoadObservations.Append({module, hash, order});
  return order;
}

uint64_t FindUbisoftCandidateLoadOrder(HMODULE module, const wchar_t* path) {
  const auto hash = ce::overlay_compat::HashOverlayModulePathInsensitive(
      path, ce::overlay_compat::OverlayPathIdentity::kUbisoft);
  uint64_t order = 0;
  g_UbisoftLoadObservations.VisitRecent([&](uint64_t, const UbisoftLoadObservation& observation) {
    if (observation.module == module) {
      order = hash && observation.pathHash == hash ? observation.order : 0;
    }
  });
  return order;
}

}  // namespace
static std::atomic<unsigned long long> g_CoalescedModuleLoadReturns{0};
static std::atomic<unsigned long long> g_FallbackModuleLoadReturns{0};
// Loader notifications that signaled the hook-thread wake event. A module-load storm
// turns into one hook-scan pass per notification, so the hook thread reports this
// counter in its stage line to keep that churn attributable.
static std::atomic<unsigned long long> g_DllNotificationWakes{0};
// Set by the loader notification when a DLSS driver-settings consumer appeared; serviced by the hook thread.
static std::atomic<bool> g_DlssDrsConsumerSweepNeeded{false};

// The DLSS consumers' nvapi_QueryInterface goes through CE for either of the two things that answer
// there: a configured driver-settings override, or flip metering a translation NVAPI cannot provide.
static bool IsNvApiConsumerRoutingWanted() {
  return ce::ngx_drs::IsArmed() || ce::flip_metering_bridge::IsTranslatedNvApiResident();
}

static VOID CALLBACK OverlayDllNotificationCallback(ULONG reason,
                                                    PCLDR_DLL_NOTIFICATION_DATA data,
                                                    PVOID /*context*/) {
  // Before any early return: a cached address->module identity must never outlive its image.
  // The module-set generation also gates the FFX module rescan (ffx_module_rescan_policy.h).
  if (reason == LDR_DLL_NOTIFICATION_REASON_UNLOADED) {
    ce::overlay_compat::module_address_cache::NoteModuleUnloaded();
  } else if (reason == LDR_DLL_NOTIFICATION_REASON_LOADED) {
    ce::overlay_compat::module_address_cache::NoteModuleLoaded();
    // Also before them: a frame-generation runtime has to end the originator memo before its code can present, and a
    // dormant runtime's load counts as well, because the memo outlives the dormancy.
    DXGIShared::NoteModuleForPresentOriginator(data ? static_cast<HMODULE>(data->DllBase) : nullptr);
  }
  if (!data || !data->BaseDllName || !data->BaseDllName->Buffer ||
      data->BaseDllName->Length == 0) {
    return;
  }
  if (HookIsShuttingDown()) {
    // The next active service pass performs a full retained-module identity
    // refresh; do not install hooks or touch UE/vendor state under the loader
    // lock while the resident runtime is dormant.
    g_OverlayIdentityRefreshNeeded.store(true, std::memory_order_release);
    return;
  }
  // Narrow the (short) base name on the stack — loader-safe, no allocation.
  char base[128];
  const wchar_t *wide = data->BaseDllName->Buffer;
  const size_t wideChars = data->BaseDllName->Length / sizeof(wchar_t);
  size_t n = 0;
  for (; n < wideChars && n < (sizeof(base) - 1); ++n) {
    const wchar_t c = wide[n];
    base[n] = (c > 0 && c < 128) ? static_cast<char>(c) : '?';
  }
  base[n] = '\0';

  // Only ambiguous basenames need a resolved path. Keep the short basename
  // for ordinary notifications, including long paths.
  const bool ubisoftCandidate = ce::overlay_compat::IsUbisoftOverlayCandidateBaseName(base);
  wchar_t fullPath[MAX_PATH] = {};
  if (ubisoftCandidate && data->FullDllName && data->FullDllName->Buffer && data->FullDllName->Length > 0 &&
      data->FullDllName->Length < sizeof(fullPath)) {
    std::memcpy(fullPath, data->FullDllName->Buffer, data->FullDllName->Length);
  }

  if (reason == LDR_DLL_NOTIFICATION_REASON_LOADED) {
    // Before the module's DllMain when the loader has bound its imports by now; otherwise
    // queued for the post-load pass in NotifyHookModuleLoaded.
    ce::module_replacement::RebindLoadedModule(static_cast<HMODULE>(data->DllBase));
    IATHook::PatchDynamicGraphicsImportsForLoadedModule(static_cast<HMODULE>(data->DllBase));
    UE5::NotifyModuleLoaded(static_cast<HMODULE>(data->DllBase));
    // Real load notification: also record load order so a later overlay that
    // displaces another overlay's Present entry jump (e.g. RTSS after Steam)
    // can be identified as the chain owner.
    const uint64_t candidateOrder = ubisoftCandidate
        ? ObserveUbisoftCandidateLoad(static_cast<HMODULE>(data->DllBase), fullPath) : 0;
    const char *matched = fullPath[0]
        ? ce::overlay_compat::NoteModuleLoadedForOverlayCacheFromNotification(fullPath, candidateOrder)
        : ce::overlay_compat::NoteModuleLoadedForOverlayCacheFromNotification(base);
    if (matched) {
      HookLog("DllNotification: third-party overlay module loaded: %s", matched);
      // Loader-free bookkeeping only. A foreign overlay joining a Present entry CE has
      // already prepended over is the one case the install-time
      // ShouldLeavePresentEntryToForeignOverlayChain decision cannot cover: from here on
      // that overlay restores/re-hooks those five bytes around CE's patch on every call,
      // and whichever of the two re-hooks while the other's patch is live records it as
      // its "next", so an overlay can silently drop out of the chain. This is the
      // inject-after-CE order (RTSS after Capture Engine), not just the two-overlay case,
      // so name the state whenever ANY tracked overlay meets CE's prepend. Make it
      // visible instead of leaving it to be re-diagnosed from overlay-disappearance or
      // stutter reports.
      // Only a real CE prepend has that problem. In the left-to-foreign-chain mode CE's
      // Present view is a deep body hook that owns no entry bytes, so a late-joining
      // overlay composes with the others exactly as it would without CE.
      if (DXGIShared::HasPrependedPresentEntryHook() &&
          ce::overlay_compat::CountLoadedTrackedOverlayModules(
              ce::overlay_compat::TrackedOverlaySubset::kOverlay) >= 1) {
        static std::atomic<bool> s_lateOverlayJoinLogged{false};
        if (!s_lateOverlayJoinLogged.exchange(true, std::memory_order_acq_rel)) {
          HookLogImportant(
              "DllNotification: third-party overlay %s joined a Present entry CE already prepended over; "
              "CE cannot leave that entry retroactively, so the foreign overlay(s) and CE now share those five "
              "bytes through their save/restore cycles and an overlay may stop drawing "
              "(start it before the game to get the wrapper-only coexistence path)",
              matched);
        }
      }
      // Name the entry dance itself: a few read-only samples of the shared entry
      // bytes between presents, taken on the hook thread (see
      // ServicePresentEntryChainStateProbe).
      DXGIShared::ArmPresentEntryChainStateProbe(matched);
    }
    // Record the resolved full path for the configurable graphics runtime
    // family on every load mechanism (LoadLibrary, LdrLoadDll, dependent
    // loads). This is the authoritative evidence of which physical DLL the
    // game actually uses - the redirect logs alone only prove the redirect
    // decision, not which copy won.
    // The NGX model cache (C:\ProgramData\NVIDIA\NGX\models\sl_*_0\...) loads
    // Streamline plugins under hashed names (1B0_E658703.dll etc.) that never
    // match the sl.* base-name family, so classify the resolved full path too.
    // UTF-8 without a byte cap: a non-ASCII path can need more than MAX_PATH bytes.
    const std::string resolvedPath = ce::runtime_override_path::ModulePath(static_cast<HMODULE>(data->DllBase));
    const char* narrowPath = resolvedPath.c_str();
    const bool hasPath = !resolvedPath.empty();
    if (hasPath) {
      // Which physical image provides the Streamline core decides whether CE's
      // override may still be applied to the remaining plugins at all.
      NoteRuntimeModuleLoadedForOverridePolicy(narrowPath);
      ce::streamline_interposer_takeover::NoteTakeoverInterposerMapped(
          static_cast<HMODULE>(data->DllBase), narrowPath);
    }
    // Every image the loader maps reaches this notification, unlike NotifyHookModuleLoaded,
    // which only sees loads that pass through CE's LoadLibrary/LdrLoadDll hooks. A Streamline
    // core the title maps while CE's startup is still running (before the LdrLoadDll hook and
    // after the startup sweeps) was never offered the GetProcAddress import patch, so its
    // DRS reads went to the driver and the configured multi-frame answers were never
    // delivered (Witcher 3 + ReShade, 20261009_110607: a second sl.common copy was mapped by
    // CE's own preload and the game's live one slipped through). Patching the import here, on
    // the loading thread before its LoadLibrary returns, is ordered ahead of any resolution
    // that module can make; the cached-pointer retarget (which pins modules) stays with the
    // hook thread.
    if (ce::ngx_drs::IsDlssDrsConsumerModuleLoaded(base, data->DllBase)) {
      if (IsNvApiConsumerRoutingWanted()) {
        PatchDlssDrsConsumerImport(static_cast<HMODULE>(data->DllBase), base, "loader notification");
      }
      g_DlssDrsConsumerSweepNeeded.store(true, std::memory_order_release);
    }
    if (ce::graphics_runtime::IsRuntimeModuleBaseName(base) ||
        (hasPath && ce::graphics_runtime::IsNgxModelRepositoryPath(narrowPath))) {
      // Read from the mapping (no loader call): two builds can share a file version and a
      // size, and a runtime that changed between a working and a failing session must be
      // visible in the log (logs/20261110_152655: sl.dlss_g 2.14.16-rc2 vs October's 2.14.0).
      const std::string build = ModuleBuildIdentity(static_cast<HMODULE>(data->DllBase));
      if (hasPath) {
        HookLogImportant("Loader: runtime module loaded: %s -> %s (base=%p size=0x%zX build=%s%s)", base,
                         narrowPath, data->DllBase, static_cast<size_t>(data->SizeOfImage),
                         build.empty() ? "unversioned" : build.c_str(),
                         ce::graphics_runtime::IsNgxModelRepositoryPath(narrowPath)
                             ? ", NGX model repository"
                             : "");
      } else {
        HookLogImportant("Loader: runtime module loaded: %s (base=%p size=0x%zX build=%s, path unavailable)",
                         base, data->DllBase, static_cast<size_t>(data->SizeOfImage),
                         build.empty() ? "unversioned" : build.c_str());
      }
    }
  } else if (reason == LDR_DLL_NOTIFICATION_REASON_UNLOADED) {
    UE5::NotifyModuleUnloaded(data->DllBase, data->SizeOfImage);
    // Before anything below can lead to a reload being hooked: the hook records of this image are history.
    InlineHook::NoteImageUnloaded(data->DllBase, data->SizeOfImage);
    const char *matched = fullPath[0]
        ? ce::overlay_compat::NoteModuleUnloadedForOverlayCache(fullPath)
        : ce::overlay_compat::NoteModuleUnloadedForOverlayCache(base);
    if (matched) {
      HookLog("DllNotification: third-party overlay module unloaded: %s", matched);
    }
    // Games can unload the whole Streamline stack when toggling DLSS FG off.
    // Stale CE hook slots pointing into the departing image generation must be
    // invalidated here (loader-safe: interlocked/atomic writes + light logging),
    // or the next reload can land a different sl.* module inside the old range
    // and stale trampolines jump mid-instruction into it (20260612_003407).
    if (ce::streamline_runtime_policy::ShouldInvalidateStreamlineHooksOnModuleUnload(base)) {
      StreamlineHook::OnModuleUnloaded(data->DllBase, data->SizeOfImage, base);
    }
    RemixHook::OnModuleUnloaded(data->DllBase, data->SizeOfImage, base);
    // GTA V Enhanced unloads amd_fidelityfx_dx12.dll after every FSR session; CE's entry breakpoints must not
    // outlive the image they were armed in (20260925_172935).
    if (ce::overlay_compat::IsFFXFrameGenerationModulePath(base)) {
      FFXHook::OnModuleUnloaded(data->DllBase, data->SizeOfImage, base);
    }
    XeFGHook::OnModuleUnloaded(data->DllBase, base);
    // A prepend over another component's entry jump publishes a trampoline that forwards into that
    // component's code; when the component unloads, that memory leaves the process while CE keeps the
    // pointer. One relaxed increment here (no lock, no allocation - this runs in the loader) is the
    // epoch every chained caller re-checks before it forwards again. Strange Brigade DX12,
    // logs/20261201_220607: RTSSHooks64.dll unloaded, the freed D3D12Core ECL relay took the next
    // overlay submit with it (0xC0000005 at 0x7FFB5BB30178, MEM_FREE).
    InlineHook::NoteChainedForwardModuleUnload();
  }
  g_OverlayIdentityRefreshNeeded.store(true, std::memory_order_release);
  g_DllNotificationWakes.fetch_add(1, std::memory_order_release);
  if (g_hCheckHooksEvent)
    SetEvent(g_hCheckHooksEvent);
}

unsigned long long DllNotificationWakeCount() {
  return g_DllNotificationWakes.load(std::memory_order_relaxed);
}

unsigned long long LoadedModuleSetGeneration() {
  // +1: a generation is never 0 while notifications are active.
  return g_DllNotificationsActive.load(std::memory_order_acquire)
             ? g_DllNotificationWakes.load(std::memory_order_acquire) + 1
             : 0;
}

unsigned long long ModuleLoadReturnCount(bool fallback) {
  return (fallback ? g_FallbackModuleLoadReturns : g_CoalescedModuleLoadReturns).load(std::memory_order_relaxed);
}

#ifdef CE_FLOW_TEST
extern "C" __declspec(dllexport) bool CEFlow_SetDllNotificationsActive(bool active) {
  return g_DllNotificationsActive.exchange(active, std::memory_order_acq_rel);
}
#endif

void RefreshThirdPartyOverlayIdentityCache() {
  if (!g_OverlayIdentityRefreshNeeded.exchange(false, std::memory_order_acq_rel))
    return;

  std::vector<HMODULE> modules;
  if (!ce::EnumerateProcessModules(GetCurrentProcess(), modules)) {
    // Preserve the last complete bank and retry on the next service pass. An
    // empty replacement published from a transient enumeration failure would
    // briefly misclassify generic ReShade/Special K proxy filenames.
    g_OverlayIdentityRefreshNeeded.store(true, std::memory_order_release);
    return;
  }

  struct IdentifiedPath {
    char narrow[MAX_PATH] = {};
    wchar_t wide[MAX_PATH] = {};
    HMODULE retainedUbisoft = nullptr;
  } identifiedPaths[ce::overlay_compat::kIdentifiedOverlayPathSlotCount];
  size_t identifiedPathCount = 0;
  bool reshadeProxy = false;
  bool specialKProxy = false;
  bool optiScalerProxy = false;
  for (HMODULE module : modules) {
    HMODULE retained = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCSTR>(module), &retained))
      continue;
    char path[MAX_PATH] = {};
    const DWORD length = GetModuleFileNameA(retained, path, MAX_PATH);
    if (length > 0 && length < MAX_PATH) {
      const char* baseName = ce::overlay_compat::detail::ExtractBaseName(path);
      const bool isUbisoftCandidate = ce::overlay_compat::IsUbisoftOverlayCandidateBaseName(baseName);
      const bool isUbisoft = isUbisoftCandidate &&
                             (ce::overlay_compat::HasUbisoftLauncherPathSegment(path) ||
                              ModuleVersionStringContains(retained, "Ubisoft"));
      if (!isUbisoftCandidate) {
        ce::overlay_compat::NoteModuleLoadedForOverlayCache(path);
      }
      const bool proxyCandidate = ce::overlay_compat::IsThirdPartyGraphicsProxyCandidateName(baseName);
      const bool isReshade = GetProcAddress(retained, "ReShadeVersion") != nullptr ||
                             GetProcAddress(retained, "ReShadeRegisterAddon") != nullptr ||
                             GetProcAddress(retained, "ReShadeUnregisterAddon") != nullptr ||
                             (proxyCandidate && ModuleVersionStringContains(retained, "ReShade"));
      const bool isSpecialK = GetProcAddress(retained, "SK_GetDLL") != nullptr ||
                              GetProcAddress(retained, "SK_Inject_GetRecord") != nullptr ||
                              (proxyCandidate && ModuleVersionStringContains(retained, "Special K"));
      const bool isOptiScaler = proxyCandidate && ModuleVersionStringContains(retained, "OptiScaler");
      if (isReshade || isSpecialK || isOptiScaler || isUbisoft) {
        if (identifiedPathCount < ce::overlay_compat::kIdentifiedOverlayPathSlotCount) {
          auto& identified = identifiedPaths[identifiedPathCount++];
          strncpy_s(identified.narrow, _countof(identified.narrow), path, _TRUNCATE);
          const DWORD wideLength = GetModuleFileNameW(retained, identified.wide, MAX_PATH);
          if (wideLength >= MAX_PATH) {
            identified.wide[0] = L'\0';
          }
          if (isUbisoft) {
            // Publish the identity and its presence before releasing the loader
            // reference. Otherwise an unload can clear the bit before it is set.
            identified.retainedUbisoft = retained;
            retained = nullptr;
          }
        }
        reshadeProxy |= isReshade;
        specialKProxy |= isSpecialK;
        optiScalerProxy |= isOptiScaler;
      }
    }
    if (retained) {
      FreeLibrary(retained);
    }
  }

  // Start the publication transaction only after every loader/file-version
  // query has completed. Once the sequence is odd, the remainder is fixed-size
  // atomic publication and cannot abandon the bank halfway through.
  const uint32_t identityBank = ce::overlay_compat::BeginIdentifiedThirdPartyOverlayModulePathRefresh();
  for (size_t i = 0; i < identifiedPathCount; ++i) {
    const auto& identified = identifiedPaths[i];
    const auto identity = identified.retainedUbisoft ? ce::overlay_compat::OverlayPathIdentity::kUbisoft
                                                     : ce::overlay_compat::OverlayPathIdentity::kGraphicsProxy;
    ce::overlay_compat::PublishIdentifiedThirdPartyOverlayModulePathToBank(identified.narrow, identityBank, identity);
    if (identified.wide[0]) {
      ce::overlay_compat::PublishIdentifiedThirdPartyOverlayModulePathToBank(identified.wide, identityBank, identity);
    }
  }

  ce::overlay_compat::SetIdentifiedOverlayIdentityLoaded("CE.ReShadeProxyIdentity", reshadeProxy);
  ce::overlay_compat::SetIdentifiedOverlayIdentityLoaded("CE.SpecialKProxyIdentity", specialKProxy);
  ce::overlay_compat::SetIdentifiedOverlayIdentityLoaded("CE.OptiScalerProxyIdentity", optiScalerProxy);
  ce::overlay_compat::CommitIdentifiedThirdPartyOverlayModulePathRefresh(identityBank);
  bool ubisoft = false;
  for (size_t i = 0; i < identifiedPathCount; ++i) {
    const auto& identified = identifiedPaths[i];
    if (identified.retainedUbisoft) {
      const uint64_t observedOrder = FindUbisoftCandidateLoadOrder(identified.retainedUbisoft, identified.wide);
      const char* matched = observedOrder
          ? ce::overlay_compat::NoteModuleLoadedForOverlayCacheFromNotification(identified.narrow, observedOrder)
          : ce::overlay_compat::NoteModuleLoadedForOverlayCache(identified.narrow);
      ubisoft |= matched != nullptr;
      FreeLibrary(identified.retainedUbisoft);
    }
  }

  const uint32_t identityMask = (reshadeProxy ? 1u : 0u) | (specialKProxy ? 2u : 0u) |
                                (optiScalerProxy ? 4u : 0u) | (ubisoft ? 8u : 0u);
  static std::atomic<uint32_t> lastIdentityMask{UINT32_MAX};
  if (lastIdentityMask.exchange(identityMask, std::memory_order_acq_rel) != identityMask) {
    HookLogImportant("Third-party overlay identities changed (ReShade=%d SpecialK=%d OptiScaler=%d Ubisoft=%d)",
                     reshadeProxy ? 1 : 0, specialKProxy ? 1 : 0, optiScalerProxy ? 1 : 0, ubisoft ? 1 : 0);
  }
}

// Seeds already-loaded overlays and registers the load/unload notification. MUST be called
// off the Present thread and after DllMain returns (i.e. from HookThread) — registering and
// the one-time GetModuleHandleA seed walk are not safe under the DllMain loader lock.
void InitializeThirdPartyOverlayDetection() {
  static std::atomic<bool> s_initialized{false};
  bool expected = false;
  if (!s_initialized.compare_exchange_strong(expected, true)) {
    return;
  }

  // Register before the seed walk. A DLL that loads or unloads during the walk
  // is then reflected by the callback as well, so there is no observation gap
  // between the initial snapshot and continuous notification coverage.
  HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
  auto registerFn = ntdll ? reinterpret_cast<PFN_LdrRegisterDllNotification>(
                                GetProcAddress(ntdll, "LdrRegisterDllNotification"))
                          : nullptr;
  if (registerFn) {
    const NTSTATUS status =
        registerFn(0, &OverlayDllNotificationCallback, nullptr, &g_DllNotificationCookie);
    if (status == 0) {
      g_DllNotificationsActive.store(true, std::memory_order_release);
      // Every unload now reaches NoteModuleUnloaded, which is what makes cached module
      // identity safe to serve on the Present/ECL paths.
      ce::overlay_compat::module_address_cache::Enable();
      HookLog("Third-party overlay detection: LdrRegisterDllNotification active (cookie=%p); "
              "loader-free module identity cache enabled; image changes own background hook/UE discovery",
              g_DllNotificationCookie);
    } else {
      HookLog("Third-party overlay detection: LdrRegisterDllNotification FAILED (0x%lX) — "
              "falling back to LoadLibrary/LdrLoadDll notifications only",
              static_cast<unsigned long>(status));
    }
  } else {
    HookLog("Third-party overlay detection: LdrRegisterDllNotification unavailable — falling "
            "back to LoadLibrary/LdrLoadDll notifications only");
  }

  const uint32_t seeded = ce::overlay_compat::SeedThirdPartyOverlayModuleCacheFromLoader();
  RefreshThirdPartyOverlayIdentityCache();
  // Without the notification a later load could not end the originator memo, so the seed stays incomplete and every
  // Present keeps walking.
  if (g_DllNotificationsActive.load(std::memory_order_acquire)) {
    DXGIShared::SeedPresentOriginatorModules();
  }
  const char *seededName = ce::overlay_compat::GetLoadedThirdPartyOverlayModuleName();
  HookLog("Third-party overlay detection: seed scan bits=0x%X active=%s", seeded,
          seededName ? seededName : "none");
}

void NotifyHookModuleLoaded(HMODULE module, const char *moduleNameOrPath) {
  if (!module || HookIsShuttingDown())
    return;

  ce::module_replacement::NoteLoadReturned(module);
  IATHook::PatchDynamicGraphicsImportsForLoadedModule(module);
  ce::streamline_interposer_takeover::NoteTakeoverInterposerMapped(module, moduleNameOrPath);

  // Modules that loaded after the initial IAT snapshot keep their real
  // LoadLibrary* imports; patch them here so their internal runtime loads
  // (e.g. sl.common.dll loading the DLSS plugins) reach the redirect and
  // module-load observation. No-op when no redirection overrides are
  // configured.
  PatchLoadLibraryIatForLateLoadedModule(module, moduleNameOrPath);

  // The CreateProcess half of the same snapshot problem, and unconditional:
  // `_nvngx.dll`/`nvngx.dll` import CreateProcessA/W and map when the game
  // initialises DLSS, which can be long after both IAT passes. Without this the
  // `ngx_ota=off` refusal and child-process injection both miss such a module
  // entirely.
  PatchProcessCreationIatForLateLoadedModule(module, moduleNameOrPath);

  // A DLL just loaded. Update third-party-overlay detection ONLY if this module is itself a
  // known overlay module — a cheap base-name compare, no loader walk. Unrelated loads (e.g.
  // d3d11.dll churn during the Alt+Tab mode switch) must NOT touch the detection state, so the
  // Present hot path never has to re-walk the loader. Full load/unload coverage is provided by
  // the LdrRegisterDllNotification callback; this is the belt-and-suspenders load path.
  if (!g_DllNotificationsActive.load(std::memory_order_acquire) && moduleNameOrPath) {
    if (ce::overlay_compat::IsUbisoftOverlayCandidateBaseName(
            ce::overlay_compat::ExtractModuleBaseName(moduleNameOrPath))) {
      wchar_t path[MAX_PATH] = {};
      const DWORD length = GetModuleFileNameW(module, path, MAX_PATH);
      if (length > 0 && length < MAX_PATH) {
        const uint64_t observedOrder = ObserveUbisoftCandidateLoad(module, path);
        ce::overlay_compat::NoteModuleLoadedForOverlayCacheFromNotification(path, observedOrder);
      }
    } else {
      ce::overlay_compat::NoteModuleLoadedForOverlayCacheFromNotification(moduleNameOrPath);
    }
  }

  if (!ce::hook_diag_isolate::SkipCrashHandler()) {
    TryInstallMiniDumpWriteDumpHookForModule(module, moduleNameOrPath);
  }
  if (!ce::hook_diag_isolate::SkipStreamlineNgxHooks()) {
    StreamlineHook::OnModuleLoaded(module, moduleNameOrPath);
    RemixHook::OnModuleLoaded(module, moduleNameOrPath);
    // XeSS frame generation and XeLL: detoured at their exports before the loader returns to the caller, whose
    // first call (OptiScaler resolves them right away) must already reach CE.
    XeFGHook::OnModuleLoaded(module, moduleNameOrPath);

    // nvngx.dll is loaded by sl.common.dll, which then resolves every NGX entry
    // point with GetProcAddress. Hook its exports here, inside LoadLibrary,
    // so the first resolution already lands on our detours.
    NVNGXHook::Get().OnModuleLoaded(module, moduleNameOrPath);
  }

  // Inject-side fallback for OpenGL and late/reloaded ICDs. LoadLibrary/LdrLoadDll
  // notifications run after the original loader call returns, so Vulkan's required
  // pre-device timing is owned by the Vulkan layer instead.
  ce::nv_lod_spread::OnModuleLoaded(module, moduleNameOrPath);

  // Detect nvapi64.dll loading — trigger Reflex limiter initialization immediately
  // so our dynamic hook is registered before the game calls GetProcAddress.
  if (moduleNameOrPath) {
    const char *baseName = strrchr(moduleNameOrPath, '\\');
    baseName = baseName ? baseName + 1 : moduleNameOrPath;
    const char *slash = strrchr(baseName, '/');
    baseName = slash ? slash + 1 : baseName;
    if (_stricmp(baseName, "d3d8.dll") == 0) {
      HookLog("NotifyHookModuleLoaded: d3d8.dll detected - preparing DX8 hooks");
      DX8Hook_OnModuleLoaded();
    }
    if (_stricmp(baseName, "nvapi64.dll") == 0 || _stricmp(baseName, "nvapi.dll") == 0) {
      // Init() defers while no device has named its implementation yet (reflex_limiter.h):
      // resolving here would install the filtered nvapi_QueryInterface hook for a process
      // that may still turn out to present through a replacement D3D11 implementation.
      HookLog("NotifyHookModuleLoaded: %s detected — offering it to the Reflex limiter", baseName);
      g_ReflexLimiter.Init();
      ArmNgxDrsOverridesIfConfigured(baseName, false);
    }
    // The DLSS frame generation runtimes read their driver settings through
    // nvapi_QueryInterface, which they resolve with GetProcAddress after their
    // own load completes. Patch that import here so the first resolution
    // already reaches CE's dispatcher. `IsDlssDrsConsumerModuleLoaded` also
    // recognizes a Streamline plugin the driver downloaded over the air, whose
    // file name is content-addressed and says nothing.
    if (ce::ngx_drs::IsDlssDrsConsumerModuleLoaded(moduleNameOrPath, module)) {
      // Under the loader lock: arm, but leave the module sweep (which pins and
      // releases modules) to the hook thread.
      ArmNgxDrsOverridesIfConfigured(baseName, false);
      if (IsNvApiConsumerRoutingWanted()) {
        PatchDlssDrsConsumerImport(module, baseName, "module load");
      }
    }
    if (!ce::hook_diag_isolate::SkipStreamlineNgxHooks() &&
        ce::overlay_compat::IsFFXFrameGenerationModulePath(moduleNameOrPath)) {
      HookLogImportant(
          "NotifyHookModuleLoaded: %s detected - initializing FFX hooks immediately for native FSR callback bridge",
          baseName);
      // This image's own create entry first: Init() finds runtimes by name, which names only the first image
      // loaded under it.
      FFXHook::NoteRuntimeImageLoaded(module, moduleNameOrPath);
      FFXHook::Init();
    }
    // CRITICAL FIX: Hook d3d11.dll at LoadLibrary time, BEFORE the game calls
    // GetProcAddress. UE3 caches D3D11 context vtable function pointers (Draw
    // etc.) at startup. If our IAT/dynamic hooks are installed too late (e.g.
    // from the HookThread's periodic scan), the game gets the real
    // D3D11CreateDevice pointer, creates the device, and UE3 caches the
    // original vtable entries — completely bypassing our vtable detours.
    //
    // By installing D3D11 hooks here, inside LoadLibrary before it returns,
    // our GetProcAddress hook intercepts the game's subsequent
    // GetProcAddress(d3d11.dll, "D3D11CreateDevice") and returns
    // Wrapped_D3D11CreateDevice instead. The wrapper creates a wrapped
    // device/context, and vtable hooks installed during device creation
    // actually intercept Draw calls.
    if (_stricmp(baseName, "d3d11.dll") == 0) {
      // Dynamic registration still precedes the caller's first GetProcAddress.
      // New importers are patched individually by the loader notification;
      // bootstrap/hook-thread passes own process-wide scans.
      IATHook::InitializeD3D11Hooks(false);
      // Preserve FFX dynamic registration at the same early-load boundary.
      if (!ce::hook_diag_isolate::SkipStreamlineNgxHooks()) {
        FFXHook::RegisterDynamicHooks();
      }
    }
    if (_stricmp(baseName, "dxgi.dll") == 0) {
      if (!DXGIShared::IsVulkanActive()) {
        InstallGlobalVTableHooks();
      }
    }
  }


  // A successful loader call can merely add a reference to an existing image.
  // With native notifications, actual load/unload edges already queue discovery;
  // re-queuing here made repeated runtime loads continuously wake the hook thread
  // and scan the same UE literals. Keep the synchronous hooks above on every
  // return, and retain the complete fallback when registration is unavailable.
  if (!g_DllNotificationsActive.load(std::memory_order_acquire)) {
    g_FallbackModuleLoadReturns.fetch_add(1, std::memory_order_relaxed);
    g_OverlayIdentityRefreshNeeded.store(true, std::memory_order_release);
    UE5::NotifyModuleLoaded(module);
    if (g_hCheckHooksEvent)
      SetEvent(g_hCheckHooksEvent);
  } else {
    g_CoalescedModuleLoadReturns.fetch_add(1, std::memory_order_relaxed);
  }
}

void ArmManualReflexQueryHookIfConfigured(const char *source) {
  if (!g_ReflexLimiter.IsManualLimiterConfiguredOrActive())
    return;

  // Games can cache NvAPI function pointers long before CE's first Present.
  // Arm the filtered QueryInterface path as soon as config/shared-memory state
  // proves manual Reflex mode is wanted, while keeping the existing caller
  // filter inside the Reflex limiter.
  g_ReflexLimiter.SetManualLimiterConfiguredOrActive(true);

  static std::atomic<bool> s_loggedEarlyManualReflexArm{false};
  if (!s_loggedEarlyManualReflexArm.exchange(true, std::memory_order_acq_rel)) {
    HookLogImportant(
        "ReflexLimiter: Early filtered nvapi_QueryInterface hook armed from %s "
        "manual Reflex configuration",
        source && source[0] ? source : "current");
  }
}

bool PatchDlssDrsConsumerImport(HMODULE module, const char *name, const char *via) {
  void *originalGetProcAddress = nullptr;
  const bool patched =
      IATHook::PatchIAT(module, "kernel32.dll", "GetProcAddress",
                        reinterpret_cast<void *>(&IATHook::DetourGetProcAddress),
                        &originalGetProcAddress);

  // One line per consumer module and outcome. A shared counter let nvngx_dlssg, which
  // the loader redirect rediscovers repeatedly, spend the whole budget and hide the
  // sl.* modules this patch exists for (20261008_211749). Bases are 64 KiB aligned,
  // so bit 0 carries the outcome.
  static std::mutex s_seenMutex;
  static uintptr_t s_seen[64];
  static size_t s_seenCount = 0;
  bool logIt = false;
  {
    const uintptr_t key = reinterpret_cast<uintptr_t>(module) | (patched ? 1u : 0u);
    std::lock_guard<std::mutex> guard(s_seenMutex);
    logIt = std::find(s_seen, s_seen + s_seenCount, key) == s_seen + s_seenCount;
    if (logIt && s_seenCount < _countof(s_seen)) {
      s_seen[s_seenCount++] = key;
    } else if (logIt) {
      logIt = !patched;
    }
  }
  if (logIt) {
    HookLogImportant("NGX DRS: GetProcAddress import patch on %s %s (module=%p orig=%p via=%s)", name,
                     patched ? "installed" : "FAILED", static_cast<void *>(module), originalGetProcAddress,
                     via);
  }
  return patched;
}

void PatchLoadedDlssDrsConsumers(const char *source) {
  if (!IsNvApiConsumerRoutingWanted())
    return;

  struct Sweep {
    const char *source;
    void *queryInterfaceDetour;
    uint32_t patched;
    uint32_t retargetedQueryInterface;
    uint32_t retargetedDrsGetter;
  } sweep{source, nullptr, 0, 0, 0};
#if REFLEX_IAT_HOOK_AVAILABLE
  sweep.queryInterfaceDetour = g_ReflexLimiter.QueryInterfaceDetourIfReady();
#endif
  const uint32_t found = ce::ngx_drs::ForEachLoadedDlssDrsConsumer(
      [](void *module, const char *path, void *context) {
        auto *state = static_cast<Sweep *>(context);
        const char *name = ce::overlay_compat::detail::ExtractBaseName(path);
        char via[96];
        snprintf(via, sizeof(via), "startup sweep (%s)", state->source ? state->source : "?");
        if (PatchDlssDrsConsumerImport(static_cast<HMODULE>(module), name, via)) {
          ++state->patched;
        }

        // A core that initialised NvAPI before CE attached never asks the patched import
        // again: it holds the driver's nvapi_QueryInterface in static data.
        const ce::ngx_drs::CachedNvApiRetarget retargeted =
            ce::ngx_drs::RetargetCachedNvApiPointers(module, state->queryInterfaceDetour);
        state->retargetedQueryInterface += retargeted.queryInterface;
        state->retargetedDrsGetter += retargeted.drsGetSetting;
        if (retargeted.queryInterface != 0 || retargeted.drsGetSetting != 0) {
          HookLogImportant("NGX DRS: %s had already cached the driver's NvAPI entry points; retargeted "
                           "nvapi_QueryInterface x%u and NvAPI_DRS_GetSetting x%u to CE (%s)",
                           name, retargeted.queryInterface, retargeted.drsGetSetting, via);
        }
      },
      &sweep);

  static ce::log_meter::ChangeGate s_sweepGate;
  const uint64_t sweepKey = (static_cast<uint64_t>(found) << 48) | (static_cast<uint64_t>(sweep.patched) << 32) |
                            (static_cast<uint64_t>(sweep.retargetedQueryInterface) << 16) |
                            sweep.retargetedDrsGetter;
  if (const auto verdict = s_sweepGate.Observe(sweepKey)) {
    HookLogImportant("NGX DRS: startup sweep from %s visited %u already-loaded consumer module(s), "
                     "%u GetProcAddress import(s) patched, cached NvAPI pointers retargeted: query=%u getter=%u "
                     "(detour %s; repeats suppressed=%llu)",
                     source ? source : "?", found, sweep.patched, sweep.retargetedQueryInterface,
                     sweep.retargetedDrsGetter, sweep.queryInterfaceDetour ? "ready" : "not ready",
                     static_cast<unsigned long long>(verdict.suppressed));
  }
}

void ServiceDlssDrsConsumerSweep() {
  if (!g_DlssDrsConsumerSweepNeeded.exchange(false, std::memory_order_acq_rel))
    return;
  // Retargets NvAPI pointers a consumer cached before its import was patched and reports the
  // consumer count; idempotent for modules the notification already patched.
  PatchLoadedDlssDrsConsumers("loader notification");
}

void ArmNgxDrsOverridesIfConfigured(const char *source, bool sweepLoadedModules) {
  // GetActiveGraphicsConfig() publishes the resolved values to the override unit.
  GetActiveGraphicsConfig();
  if (!IsNvApiConsumerRoutingWanted())
    return;

  // The DLSS frame generation runtimes resolve NvAPI_DRS_GetSetting (and, on a
  // translation NVAPI, the flip-metering entry points) lazily and cache the
  // pointer for the rest of the process, so the filtered nvapi_QueryInterface
  // path has to exist before the first frame generation feature is created.
  g_ReflexLimiter.EnsureNvApiQueryInterfaceInterception();

  static std::atomic<bool> s_loggedArm{false};
  if (ce::ngx_drs::IsArmed() && !s_loggedArm.exchange(true, std::memory_order_acq_rel)) {
    const ce::ngx_drs::DlssDrsOverrides overrides = ce::ngx_drs::GetConfiguredOverrides();
    HookLogImportant(
        "NGX DRS: armed the DLSS driver-settings overrides from %s (preset='%c' mode=%s fixed=%ux "
        "dynamicMax=%ux targetFps=%u)",
        source && source[0] ? source : "current",
        ce::ngx_drs::PresetIdToLetter(overrides.renderPreset),
        DlssFGModeName(overrides.frameGenerationMode),
        static_cast<unsigned>(overrides.fixedCountMultiplier),
        static_cast<unsigned>(overrides.dynamicMaxMultiplier),
        static_cast<unsigned>(overrides.dynamicTargetFps));
  }

  // Modules mapped before CE's loader notification existed were never offered the
  // import patch; see ForEachLoadedDlssDrsConsumer.
  if (sweepLoadedModules) {
    PatchLoadedDlssDrsConsumers(source);
  }
}
