#pragma once

#include <windows.h>
#include "hook/runtime/hook_clock.h"
#include <atomic>
#include <cstddef>
#include <format>
#include <iostream>
#include <mutex>
#include <string>
#include <vector>
#include "ipc_client.h"

// Legacy globals - still used during gradual migration to HookContext
// New code should prefer HOOK_CTX->member access patterns
extern IPCClient* g_IPC;
extern std::atomic<bool> g_ShuttingDown;
extern std::atomic<bool> g_GraphicsOverridesActive;
extern std::atomic<bool> g_D3D11SamplerOverridesActive;
struct SharedMemoryLayout;
extern SharedMemoryLayout* g_pSharedMem;

inline SharedMemoryLayout* GetHookSharedMemory() {
    if (g_IPC) {
        if (SharedMemoryLayout* sharedMemory = g_IPC->GetSharedMem())
            return sharedMemory;
    }
#ifndef VK_LAYER_CE_OVERLAY
    return g_pSharedMem;
#else
    return nullptr;
#endif
}

inline bool HookIsShuttingDown() {
    return g_ShuttingDown.load(std::memory_order_acquire);
}

inline void RequestHookShutdown() {
    g_ShuttingDown.store(true, std::memory_order_release);
}

inline void ResumeHookRuntime() {
    g_ShuttingDown.store(false, std::memory_order_release);
}

// Forward declare HookContext for accessor
namespace ce {
struct HookContext;
namespace fg_runtime {
enum class RuntimeMode : int;
}
}  // namespace ce

// Logging Helper
__attribute__((format(printf, 1, 2))) void HookLog(const char* fmt, ...);
__attribute__((format(printf, 2, 3))) void HookLog(LogLevel level, const char* fmt, ...);
__attribute__((format(printf, 1, 2))) void EarlyLog(const char* fmt, ...);
// Logs to hook_debug.log (respects the debugLogging flag, same as HookLog)
__attribute__((format(printf, 1, 2))) void HookLogImportant(const char* fmt, ...);
__attribute__((format(printf, 1, 2))) void NVNGXLog(const char* fmt, ...);
// Canonical cross-layer declaration (defined in hook/d3d12/dx12_hook_helpers.cpp). The dx12 hook
// internal header and the DXGI swapchain-wrapper internal header used to each declare this with
// default arguments, which breaks any translation unit that includes both of them ("redefinition
// of default argument"); keep the single declaration with defaults here.
bool ResolveCurrentProcessForeground(HWND* foregroundWindowOut = nullptr, DWORD* foregroundPidOut = nullptr);
// Build a session-aware log file path using DiscoveryInfo.logsPath with fallback
// to {moduleDir}\logs. Returns false if the path could not be constructed.
bool BuildLogFilePathForModuleAddress(const void* address, const char* fileName, char* outPath, size_t outPathLen);
// Resolve the current host session's logs directory (DiscoveryInfo.logsPath)
// with fallback to {moduleDir}\logs. Returns false if it could not be built.
bool GetSessionLogsDirectory(char* outDir, size_t outDirLen);
// A replacement host reactivated this resident hook: direct-to-file log lines
// (HookLogImportant, ring overflow) move to that host's session directory.
void RebindHookDirectLogFiles();
// The host is gone: until the next one is connected, important lines go to the file directly.
void NoteLogHostGone();
// Opens CaptureEngine's discovery mapping (session logs path, inject pid, published config) for reading;
// NULL when no host runs or the hook is isolated. Hook-only readers go through here; `ipc_client.cpp` and
// `benchmark_html_report.cpp` (shared with the Vulkan layer) open it directly, and an isolated host never
// connects IPC or finishes a benchmark.
HANDLE OpenHostDiscoveryMapping();
// For an in-process test host: the hook never sees a running CaptureEngine (its discovery mapping, logs
// session, published config or injection whitelist) and logs into `logsDirectory`. Call before the first
// log line.
void IsolateHookFromCaptureEngineHost(const char* logsDirectory);
bool IsHookIsolatedFromHost();
// The foreground window as CE sees it: GetForegroundWindow(), or for an isolated test host the window it
// designates (its never-activated test window must not take the desktop's focus).
HWND HookForegroundWindow();
void SetIsolatedHostForegroundWindow(HWND window);
void ReportLUID(uint32_t low, uint32_t high);
inline std::atomic<ULONGLONG>& LastLargePresentGapTickStorage() {
    static std::atomic<ULONGLONG> tick{0};
    return tick;
}

inline void MarkLargePresentGap() {
    LastLargePresentGapTickStorage().store(ce::hook_clock::TickCount64(), std::memory_order_release);
}

inline bool HasRecentLargePresentGap(uint32_t maxAgeMs) {
    const ULONGLONG lastTick = LastLargePresentGapTickStorage().load(std::memory_order_acquire);
    if (lastTick == 0) {
        return false;
    }
    const ULONGLONG now = ce::hook_clock::TickCount64();
    return now >= lastTick && (now - lastTick) <= maxAgeMs;
}
extern char g_ProcessName[260];
// Debug log independent of IPC

// Returns true once process teardown has begun. Set by three paths in
// main_dllmain.cpp/main.cpp: DllMain(DLL_PROCESS_DETACH, lpReserved != NULL), the
// std::atexit handler registered at module init (runs before global destructors),
// and the foreign-driven dynamic-detach path. GPU resource cleanup (Unmap,
// Release, etc.) must be skipped when this returns true because other DLLs
// (e.g. NVIDIA driver) may already be partially torn down.
bool IsProcessTerminating();

// Constants
#define HOOK_LOG_FILE "hook.log"

// Local Config (Loaded by Hook for Per-App Overrides)
#include "common/config/config.h"
extern AppConfig* g_pLocalConfig;
extern HMODULE g_hModule;
extern std::atomic<bool> g_LocalConfigLoaded;
bool CurrentProcessOwnsProcessLocalRuntimeOverrides();
HMODULE LoadRuntimeDllViaOriginal(const wchar_t* fullPath, const char* utf8Path);
void PatchLoadLibraryIatForLateLoadedModule(HMODULE module, const char* moduleNameOrPath);
void PatchProcessCreationIatForLateLoadedModule(HMODULE module, const char* moduleNameOrPath);

inline bool HookDebugLoggingEnabled() {
    if (SharedMemoryLayout* sharedMemory = GetHookSharedMemory())
        return sharedMemory->GetDebugLogging();
#ifndef VK_LAYER_CE_OVERLAY
    if (g_pLocalConfig)
        return IsDebugLoggingEnabled(g_pLocalConfig->logLevel);
#endif
    return false;
}

inline bool HookTraceLoggingEnabled() {
    if (SharedMemoryLayout* sharedMemory = GetHookSharedMemory())
        return static_cast<int>(sharedMemory->GetLogLevel()) >= static_cast<int>(LogLevel::Trace);
#ifndef VK_LAYER_CE_OVERLAY
    if (g_pLocalConfig)
        return IsTraceLoggingEnabled(g_pLocalConfig->logLevel);
#endif
    return false;
}

inline OverlayConfig GetHookOverlayConfig() {
    if (SharedMemoryLayout* sharedMemory = GetHookSharedMemory())
        return sharedMemory->ReadOverlayConfig();
#ifndef VK_LAYER_CE_OVERLAY
    if (g_pLocalConfig) {
        return g_pLocalConfig->overlay;
    }
#endif
    return OverlayConfig{};
}

inline bool HookOverlayObserverOnlyEnabled() {
    return IsOverlayObserverOnly(GetHookOverlayConfig());
}

inline bool HookOverlayObserverPolicyOnlyEnabled() {
    return IsOverlayObserverPolicyOnly(GetHookOverlayConfig());
}

inline bool HookOverlayObserverStartupPresentOnlyEnabled() {
    return IsOverlayObserverStartupPresentOnly(GetHookOverlayConfig());
}

inline bool HookOverlayDx12FocusAnalysisEnabled() {
    return IsOverlayDx12FocusAnalysis(GetHookOverlayConfig());
}

// DX12 exports this so shared routing code can distinguish a fully confirmed
// PostSL path from the still-fragile post-activation warm-up phase.
bool HookIsPostSLOverlayActiveButUnconfirmed();

// DX12 exports this narrower state so startup activation helpers can distinguish
// ProcessFrame pre-arming from the PostSL startup callback actually entering.
bool HookHasPostSLSyntheticStartupActivationEntered();

// DX12 exports this so shared routing code can tell when PostSL has already
// proved the live FG present path can render successfully at least once.
bool HookIsPostSLOverlayConfirmedRendering();

// DX12 exports this so shared routing code can keep the pure-DLSS startup
// family off the synthetic/bypass Present path for a few confirmed PostSL
// frames after the very first successful submit.
bool HookIsPostSLOverlayConfirmedButStartupSettling();

// DX12 exports this so Streamline stale-OFF suppression can survive a short
// post-settling runtime-state jitter window without extending the wider
// startup-routing / handoff-pending protection.
bool HookIsPostSLOverlayConfirmedButRuntimeStateStabilizing();
int HookGetPostSLRuntimeStateStabilizationLastFrame();

// DX12 exports this narrow stale-OFF warmup guard so Streamline can ignore
// transient inactive DLSSG polls/requests until PostSL reaches the broader
// warmup proof threshold, without extending startup routing or handoff state.
bool HookIsPostSLOverlayConfirmedButStaleOffWarmupProtected();
int HookGetPostSLStaleOffWarmupProtectionLastFrame();

// Back-compat aliases for call sites and tests that reason specifically about
// inactive GetState jitter.
bool HookIsPostSLOverlayConfirmedButGetStateOffWarmupProtected();
int HookGetPostSLGetStateOffWarmupProtectionLastFrame();

// DX12 exports this so shared routing code can distinguish the pure-DLSS
// cold-start family from the stricter post-FSR comeback path.
bool HookHasFSRFGHistory();

// DX12 exports this so shared routing and queue-selection code can tell when a
// post-FSR comeback was actually activated by an explicit Streamline SetOptions
// OFF->ON edge, not just by a later steady-state enable request after a
// provisional GetState-only activation.
bool HookHasExplicitStreamlineSetOptionsActivation();

// DX12 exports this so shared routing code can tell when the stricter post-FSR
// comeback has already reached a safe bootstrap topology even if the comeback
// never surfaced an OFF->ON SetOptions activation edge.
bool HookHasSafePostFSRBootstrapPath();

// DX12 exports this so shared DXGI Present routing can keep Streamline's
// Present-hook chain disabled while the native/runtime-owned FSR path still owns
// presentation, including the explicit native-FSR OFF teardown window before the
// swapchain returns to origGame ownership.
bool HookHasRuntimeOwnedNativeFGPresentPath();

struct PreferredOverlayFGPublicationState {
    bool valid = false;
    bool active = false;
    ce::fg_runtime::RuntimeMode runtimeMode;
    uint64_t sequence = 0;
};

uint64_t HookAllocateOverlayFGPublicationSequence();

// DX12 exports this so planner-driven overlay metric publishers can reuse the
// latest locally-computed visible FG state instead of repainting a stale plan.
bool HookTryGetPreferredOverlayFGPublicationState(PreferredOverlayFGPublicationState* state);
void HookUpdatePreferredOverlayFGPublicationState(bool active, ce::fg_runtime::RuntimeMode runtimeMode,
                                                  const char* source);

// Helper to get active config (Local > IPC)
GraphicsConfig GetActiveGraphicsConfig();
// Thread-local snapshot for draw/bind hot paths. The snapshot refreshes when the
// shared-memory config version changes and avoids copying string-heavy config on
// every sampler decision.
const GraphicsConfig& GetActiveGraphicsConfigCached();
// The same thread-local snapshot plus HashSamplerOverrideConfig of it, computed once per refresh:
// for sampler creation hooks, which a game can call on every draw.
struct SamplerConfigSnapshot {
    const GraphicsConfig* gfx = nullptr;
    uint64_t hash = 0;
};
SamplerConfigSnapshot GetActiveSamplerConfigCached();
uint32_t GetActiveGraphicsConfigVersion();
float GetActivePrerenderLimit();

// Helper to apply VSync override (reduces duplication across DX9/11/12)
// Returns the presentation interval value to use
// For DX9: D3DPRESENT_INTERVAL_* constants
// For DX11/12: DXGI_SWAP_EFFECT and sync interval
struct VSyncOverride {
    bool shouldOverride = false;
    int presentInterval = 0;  // DX9: D3DPRESENT_INTERVAL_*, DX11/12: sync interval (0 or 1)
    bool useMailbox = false;  // DX11/12: use DXGI_SWAP_EFFECT_FLIP_DISCARD for mailbox
};
VSyncOverride ResolveVSyncOverrideForMode(const std::string& vsyncMode);
VSyncOverride GetVSyncOverride();
void ProcessVSyncOverride(UINT& SyncInterval, UINT& Flags);

// Redirect all IAT entries for `fromDllBaseName` inside `hTarget` to the
// corresponding exports of `hSystemReplacement`. Used to ensure that a
// freshly-loaded system d3d11.dll uses the system dxgi.dll even when DXVK's
// dxgi.dll was already loaded under the bare name "dxgi.dll" and would
// otherwise be picked up by the Windows import-resolution mechanism.
inline void RedirectModuleImports(HMODULE hTarget, const char* fromDllBaseName, HMODULE hSystemReplacement) {
    auto* pDOS = (PIMAGE_DOS_HEADER)hTarget;
    if (pDOS->e_magic != IMAGE_DOS_SIGNATURE)
        return;
    auto* pNT = (PIMAGE_NT_HEADERS)((uint8_t*)hTarget + pDOS->e_lfanew);
    auto& importDir = pNT->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!importDir.VirtualAddress)
        return;

    auto* desc = (PIMAGE_IMPORT_DESCRIPTOR)((uint8_t*)hTarget + importDir.VirtualAddress);
    for (; desc->Name; ++desc) {
        const char* name = (const char*)((uint8_t*)hTarget + desc->Name);
        if (_stricmp(name, fromDllBaseName) != 0)
            continue;

        auto* thunk = (PIMAGE_THUNK_DATA)((uint8_t*)hTarget + desc->FirstThunk);
        auto* orig =
            desc->OriginalFirstThunk ? (PIMAGE_THUNK_DATA)((uint8_t*)hTarget + desc->OriginalFirstThunk) : thunk;

        for (; thunk->u1.Function; ++thunk, ++orig) {
            FARPROC replacement = nullptr;
            if (orig->u1.Ordinal & IMAGE_ORDINAL_FLAG) {
                replacement = GetProcAddress(hSystemReplacement, (LPCSTR)(orig->u1.Ordinal & 0xFFFF));
            } else {
                auto* info = (PIMAGE_IMPORT_BY_NAME)((uint8_t*)hTarget + orig->u1.AddressOfData);
                replacement = GetProcAddress(hSystemReplacement, (LPCSTR)info->Name);
            }
            if (replacement && (FARPROC)thunk->u1.Function != replacement) {
                DWORD oldProt;
                VirtualProtect(&thunk->u1.Function, sizeof(void*), PAGE_READWRITE, &oldProt);
                thunk->u1.Function = (ULONG_PTR)replacement;
                VirtualProtect(&thunk->u1.Function, sizeof(void*), oldProt, &oldProt);
            }
        }
        break;
    }
}
