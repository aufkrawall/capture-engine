#include "common/platform/loaded_pe_image.h"
/**
 * IAT/EAT patching primitives
 *
 * Import- and export-table walking and patching, plus the tables that track
 * what has been patched so it can be restored. The per-API installation that
 * uses these lives in iat_hook_init.cpp.
 */

#include "iat_hook.h"
#include "module_pin.h"
#include <d3d12.h>
#include <psapi.h>
#include <tlhelp32.h>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>
#include "hook/d3d11/dx11_hook.h"
#include "hook/d3d12/dx12_sampler_hooks.h"
#include "hook/ddraw/lod_helper.h"
#include "common/platform/module_enumeration.h"
#include "hook/overlay/overlay_compat.h"
#include "hook/overrides/sampler_override_utils.h"
#include "common/logging/log_meter.h"
#include "hook/runtime/hook_common.h"
#include "hook/runtime/hook_diag_isolate.h"
#include "hook/streamline/streamline_interposer_takeover.h"
#include "iat_import_table.h"
#include "iat_baseline_transaction.h"
#include "hook/wrappers/wrapper_hooks.h"
#include "iat_hook_internal.h"

namespace IATHook {

// Registries declared in iat_hook_internal.h.
#ifdef CE_FLOW_TEST
static std::atomic<uint64_t> s_graphicsImportSweeps{0};
uint64_t GraphicsImportSweepCountForTesting() {
    return s_graphicsImportSweeps.load(std::memory_order_relaxed);
}
#endif
std::mutex g_DynamicHookLock;
std::unordered_map<std::string, DynamicHookEntry> g_DynamicHooks;
std::mutex g_PatchLock;
std::vector<PatchedEntry> g_PatchedEntries;

static bool TryGetTrackedOriginalForPatchedEntry(HMODULE targetModule, const char* sourceModule,
                                                 const char* functionName, void* hookFunction, void** iatEntry,
                                                 void** outOriginal) {
    if (!targetModule || !sourceModule || !functionName || !hookFunction || !iatEntry) {
        return false;
    }

    std::lock_guard<std::mutex> lock(g_PatchLock);
    for (const auto& entry : g_PatchedEntries) {
        if (entry.targetModule == targetModule && _stricmp(entry.sourceModule.c_str(), sourceModule) == 0 &&
            entry.functionName == functionName && entry.hookFunction == hookFunction && entry.iatEntry == iatEntry) {
            if (outOriginal && entry.originalFunction) {
                *outOriginal = entry.originalFunction;
            }
            return true;
        }
    }
    return false;
}

// ============================================================================
// Module Validation
// ============================================================================

// Validates that a module handle is still valid and loaded
// This prevents crashes when a module is unloaded between EnumProcessModules
// and the actual memory access (race condition).
static bool IsModuleValid(HMODULE hModule) {
    if (!hModule)
        return false;

    // Use GetModuleInformation to verify the module is still loaded
    // This is safer than directly accessing the DOS header
    MODULEINFO modInfo;
    if (!GetModuleInformation(GetCurrentProcess(), hModule, &modInfo, sizeof(modInfo))) {
        return false;
    }

    // Additional check: verify the module base matches
    return (modInfo.lpBaseOfDll == hModule);
}

// Check if memory is readable using VirtualQuery
static bool IsMemoryReadable(const void* ptr, size_t size) {
    if (!ptr)
        return false;

    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery(ptr, &mbi, sizeof(mbi)) == 0) {
        return false;
    }

    // Check if memory is committed and readable
    if (mbi.State != MEM_COMMIT) {
        return false;
    }

    // Check protection flags - allow read, read-write, execute-read, etc.
    const DWORD protect = mbi.Protect;
    const DWORD access = protect & 0xFF;
    if ((protect & PAGE_GUARD) || access == PAGE_NOACCESS || access == PAGE_EXECUTE) {
        return false;
    }

    // Check if the entire range is within this region
    const uintptr_t address = reinterpret_cast<uintptr_t>(ptr);
    const uintptr_t regionBase = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    if (address < regionBase) {
        return false;
    }
    const SIZE_T offset = address - regionBase;
    return offset <= mbi.RegionSize && size <= mbi.RegionSize - offset;
}

// A caller-owned IAT replacement cannot be chained correctly from a process-
// wide detour because the detour has no call-site identity. Preserve that slot
// instead of stealing it: CE can still attach at the export body or graphics
// object vtable, while the foreign injector keeps its exact predecessor.
static bool IsForeignIATOwner(void* currentFunction, const char* sourceModule, const char* functionName) {
    HMODULE source = ce::streamline_interposer_takeover::ResolveModuleByNameForRedirect(sourceModule);
    void* expectedFunction = source ? reinterpret_cast<void*>(GetProcAddress(source, functionName)) : nullptr;
    if (!currentFunction || !expectedFunction || currentFunction == expectedFunction)
        return false;

    HMODULE expectedOwner = nullptr;
    HMODULE currentOwner = nullptr;
    HMODULE selfOwner = nullptr;
    const DWORD flags = GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT;
    if (!GetModuleHandleExA(flags, reinterpret_cast<LPCSTR>(expectedFunction), &expectedOwner))
        return false;
    if (!GetModuleHandleExA(flags, reinterpret_cast<LPCSTR>(currentFunction), &currentOwner))
        return true;
    GetModuleHandleExA(flags, reinterpret_cast<LPCSTR>(&IsForeignIATOwner), &selfOwner);
    if ((selfOwner && currentOwner == selfOwner) ||
        ce::streamline_interposer_takeover::IsOwnedStreamlineInterposerModule(sourceModule, currentOwner))
        return false;
    return currentOwner != expectedOwner;
}

// ============================================================================
// PE Parsing Helpers
// ============================================================================

struct ModuleImportView {
    BYTE* imageBase = nullptr;
    size_t imageSize = 0;
    DWORD directoryRva = 0;
    DWORD directorySize = 0;
};

static bool GetModuleImportView(HMODULE module, ModuleImportView* view) {
    if (!view)
        return false;

    // Validate module is still loaded before accessing memory
    if (!IsModuleValid(module))
        return false;

    MODULEINFO moduleInfo = {};
    if (!GetModuleInformation(GetCurrentProcess(), module, &moduleInfo, sizeof(moduleInfo)) ||
        moduleInfo.lpBaseOfDll != module || moduleInfo.SizeOfImage == 0)
        return false;

    auto* imageBase = reinterpret_cast<BYTE*>(module);
    const size_t imageSize = moduleInfo.SizeOfImage;

    // Check if DOS header memory is readable
    if (!detail::ImageRangeContains(imageSize, 0, sizeof(IMAGE_DOS_HEADER)) ||
        !IsMemoryReadable(module, sizeof(IMAGE_DOS_HEADER)))
        return false;

    auto dosHeader = reinterpret_cast<IMAGE_DOS_HEADER*>(module);
    if (dosHeader->e_magic != IMAGE_DOS_SIGNATURE || dosHeader->e_lfanew < 0 ||
        !detail::ImageRangeContains(imageSize, static_cast<uintptr_t>(dosHeader->e_lfanew),
                                    sizeof(IMAGE_NT_HEADERS)))
        return false;

    auto ntHeaders = reinterpret_cast<IMAGE_NT_HEADERS*>(imageBase + dosHeader->e_lfanew);
    if (!IsMemoryReadable(ntHeaders, sizeof(*ntHeaders)) || ntHeaders->Signature != IMAGE_NT_SIGNATURE ||
        ntHeaders->FileHeader.SizeOfOptionalHeader < sizeof(IMAGE_OPTIONAL_HEADER) ||
        ntHeaders->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR_MAGIC ||
        ntHeaders->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_IMPORT)
        return false;

    auto importDir = &ntHeaders->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (importDir->VirtualAddress == 0 || importDir->Size < sizeof(IMAGE_IMPORT_DESCRIPTOR) ||
        !detail::ImageRangeContains(imageSize, importDir->VirtualAddress, importDir->Size))
        return false;

    *view = {imageBase, imageSize, importDir->VirtualAddress, importDir->Size};
    return true;
}

static IMAGE_EXPORT_DIRECTORY* GetExportDirectory(HMODULE module, DWORD* exportSize = nullptr) {
    // Validate module is still loaded before accessing memory
    if (!IsModuleValid(module))
        return nullptr;

    const auto image = ce::pe::LoadedImage::Open(module);
    if (!image || image->headers->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_EXPORT) return nullptr;
    const auto& directory = image->headers->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!directory.VirtualAddress || directory.Size < sizeof(IMAGE_EXPORT_DIRECTORY)) return nullptr;
    const auto* exports = image->Read<IMAGE_EXPORT_DIRECTORY>(directory.VirtualAddress);
    if (!exports || !image->Contains(directory.VirtualAddress, directory.Size) ||
        !image->Read<DWORD>(exports->AddressOfNames, exports->NumberOfNames) ||
        !image->Read<WORD>(exports->AddressOfNameOrdinals, exports->NumberOfNames) ||
        !image->Read<DWORD>(exports->AddressOfFunctions, exports->NumberOfFunctions)) return nullptr;
    if (exportSize) *exportSize = directory.Size;
    return const_cast<IMAGE_EXPORT_DIRECTORY*>(exports);
}

// ============================================================================
// Core IAT Patching
// ============================================================================

struct TrackedImportContext {
    HMODULE targetModule = nullptr;
    const char* sourceModule = nullptr;
    const char* functionName = nullptr;
    void* hookFunction = nullptr;
};

static bool LookupTrackedImport(void* opaqueContext, void** iatEntry, void** originalFunction) {
    const auto* context = static_cast<const TrackedImportContext*>(opaqueContext);
    return context && TryGetTrackedOriginalForPatchedEntry(context->targetModule, context->sourceModule,
                                                            context->functionName, context->hookFunction, iatEntry,
                                                            originalFunction);
}

bool PatchIAT(HMODULE targetModule, const char* sourceModule, const char* functionName, void* hookFunction,
              void** outOriginal, bool requireResolvedCode) {
    if (!targetModule)
        targetModule = GetModuleHandle(nullptr);
    if (!sourceModule || !functionName || !hookFunction)
        return false;
    if (ce::hook_diag_isolate::SkipPrimaryExeIat()) {
        static const HMODULE kPrimaryModule = GetModuleHandleW(nullptr);
        if (targetModule == kPrimaryModule) {
            static ce::log_meter::ChangeGate skipExeIatLog;
            if (const auto verdict = skipExeIatLog.Observe(reinterpret_cast<uint64_t>(targetModule))) {
                WrapperLog("HookDiagIsolate: skipping primary executable IAT patch (%s!%s module=%p, no_exe_iat)%s",
                           sourceModule, functionName, targetModule,
                           ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
            }
            return false;
        }
    }

    ModuleImportView importView;
    if (!GetModuleImportView(targetModule, &importView))
        return false;

    HMODULE source = ce::streamline_interposer_takeover::ResolveModuleByNameForRedirect(sourceModule);
    void* expectedFunction = source ? reinterpret_cast<void*>(GetProcAddress(source, functionName)) : nullptr;
    TrackedImportContext trackingContext{targetModule, sourceModule, functionName, hookFunction};
    const detail::ImportEntryLookup lookup = detail::FindImportTableEntry(
        importView.imageBase, importView.imageSize, importView.directoryRva, importView.directorySize, sourceModule,
        functionName, expectedFunction, hookFunction, &IsMemoryReadable, &LookupTrackedImport, &trackingContext);
    if (lookup.issue != detail::ImportTableIssue::None) {
        static std::atomic<uint32_t> malformedImportLogs{0};
        const uint32_t logIndex = malformedImportLogs.fetch_add(1, std::memory_order_relaxed);
        if (logIndex < 16 || (logIndex % 512) == 0) {
            WrapperLog("IAT: Skipping malformed import table in module %p while finding %s!%s (reason=%s)",
                       targetModule, sourceModule, functionName, detail::ImportTableIssueName(lookup.issue));
        }
        return false;
    }
    if (!lookup.iatEntry)
        return false;

    auto* iatEntry = lookup.iatEntry;
    const auto currentFunction = reinterpret_cast<void*>(static_cast<uintptr_t>(iatEntry->u1.Function));
    // Loader notifications can precede import binding. Never retain an RVA as
    // an original function; the post-load observation retries once it is code.
    if (requireResolvedCode && !ce::module_pin::IsReadableCode(currentFunction, 1)) return false;
    if (currentFunction == hookFunction) {
        void* originalFunction = lookup.trackedOriginal;
        if (originalFunction ||
            TryGetTrackedOriginalForPatchedEntry(targetModule, sourceModule, functionName, hookFunction,
                                                 reinterpret_cast<void**>(&iatEntry->u1.Function),
                                                 &originalFunction)) {
            if (outOriginal && originalFunction)
                *outOriginal = originalFunction;
            static std::atomic<uint32_t> alreadyPatchedLogs{0};
            const uint32_t logIndex = alreadyPatchedLogs.fetch_add(1, std::memory_order_relaxed);
            if (logIndex < 16 || (logIndex % 1000) == 0) {
                WrapperLog("IAT: %s!%s in module %p already patched", sourceModule, functionName, targetModule);
            }
            return true;
        }
        WrapperLog("IAT: %s!%s in module %p already points at hook but original is not tracked", sourceModule,
                   functionName, targetModule);
        return false;
    }
    if (IsForeignIATOwner(currentFunction, sourceModule, functionName)) {
        static std::atomic<uint32_t> preservedOwnerLogs{0};
        const uint32_t logIndex = preservedOwnerLogs.fetch_add(1, std::memory_order_relaxed);
        if (logIndex < 64 || (logIndex % 512) == 0) {
            WrapperLog(
                "IAT: Preserving foreign owner %p for %s!%s in module %p; CE will attach "
                "through export/vtable routes",
                currentFunction, sourceModule, functionName, targetModule);
        }
        return false;
    }

    // From here to the restoring VirtualProtect below, `g_PatchLock` is held.
    //
    // It used to be taken only around the push_back, leaving the
    // VirtualProtect/write/restore window unserialized, and two CE threads
    // patching the same page then destroyed each other: A unprotects the page to
    // PAGE_READWRITE, B finishes its own patch on that page and restores
    // PAGE_READONLY, and A's InterlockedCompareExchangePointer writes into a
    // read-only page. Strange Brigade, session 20260920_224536: the hook thread's
    // PatchIATAllModulesFiltered sweep and the LoadLibrary hook's late-load pass
    // (main_redirect.cpp, PatchLateLoadedCreateProcessImports) both reached
    // steamclient64.dll's CreateProcessA/W thunks - adjacent slots in one page -
    // inside the same millisecond, and the sweep died with 0xC0000005 writing to
    // 0x7FF8B6F6B928, which !address reports as MEM_IMAGE PAGE_READONLY.
    //
    // A page's protection is process-wide state, so serializing CE's own writes
    // to it is the only way the sequence can be correct. RestoreIAT and
    // ShutdownIATHooks already hold the lock across the same three steps; this is
    // the one place that did not. Patching happens at startup and on module
    // loads, never on a hot path, so a process-wide mutex costs nothing.
    //
    // The lock starts here rather than earlier because
    // TryGetTrackedOriginalForPatchedEntry above takes it too and g_PatchLock is
    // a plain std::mutex: a second acquire on this thread would park it forever.
    std::unique_lock<std::mutex> patchLock(g_PatchLock);

    PatchedEntry trackingEntry{targetModule, {}, {}, hookFunction, currentFunction,
                               reinterpret_cast<void**>(&iatEntry->u1.Function)};
    try {
        trackingEntry.sourceModule = sourceModule;
        trackingEntry.functionName = functionName;
    } catch (...) {
        patchLock.unlock();
        WrapperLog("IAT: Could not allocate ownership record for %s!%s in module %p", sourceModule, functionName,
                   targetModule);
        return false;
    }

    DWORD oldProtect;
    if (!VirtualProtect(&iatEntry->u1.Function, sizeof(void*), PAGE_READWRITE, &oldProtect))
        return false;

    void* previousOutOriginal = outOriginal ? *outOriginal : nullptr;
    if (outOriginal)
        *outOriginal = currentFunction;
    MemoryBarrier();

    try {
        g_PatchedEntries.push_back(std::move(trackingEntry));
    } catch (...) {
        VirtualProtect(&iatEntry->u1.Function, sizeof(void*), oldProtect, &oldProtect);
        if (outOriginal)
            *outOriginal = previousOutOriginal;
        patchLock.unlock();
        WrapperLog("IAT: Could not publish ownership record for %s!%s in module %p", sourceModule, functionName,
                   targetModule);
        return false;
    }

    // Claim the slot only if no foreign injector changed it after our initial
    // read.
    void* replaced = InterlockedCompareExchangePointer(reinterpret_cast<PVOID volatile*>(&iatEntry->u1.Function),
                                                       hookFunction, currentFunction);
    VirtualProtect(&iatEntry->u1.Function, sizeof(void*), oldProtect, &oldProtect);

    if (replaced != currentFunction) {
        g_PatchedEntries.pop_back();
        patchLock.unlock();
        WrapperLog("IAT: Preserving concurrent replacement %p for %s!%s in module %p", replaced, sourceModule,
                   functionName, targetModule);
        if (outOriginal)
            *outOriginal = previousOutOriginal;
        return false;
    }

    // Nothing below touches the page or the registry, and logging while holding
    // a lock a peer may be waiting on is worth avoiding on principle.
    patchLock.unlock();

    WrapperLog("IAT: Patched %s!%s in module %p%s", sourceModule, functionName, targetModule,
               lookup.usedResolvedAddress ? " (name-less import, matched by resolved address)" : "");
    return true;
}

bool PatchIATAllModulesFiltered(const char* sourceModule, const char* functionName, void* hookFunction,
                                void** outOriginal, IATTargetModuleFilter targetFilter) {
#ifdef CE_FLOW_TEST
    s_graphicsImportSweeps.fetch_add(1, std::memory_order_relaxed);
#endif
    bool anyPatched = false;
    void* firstOriginal = nullptr;

    // Get list of all loaded modules
    std::vector<HMODULE> modules;
    if (ce::EnumerateProcessModules(GetCurrentProcess(), modules)) {
        for (size_t i = 0; i < modules.size(); ++i) {
            void* orig = nullptr;

            // helpful for debugging - see which modules we actually scan
            WCHAR szModName[MAX_PATH];
            if (GetModuleFileNameExW(GetCurrentProcess(), modules[i], szModName, MAX_PATH)) {
                if (targetFilter && !targetFilter(modules[i], szModName)) {
                    continue;
                }
                if (!IsGraphicsImportHookTargetModulePath(szModName)) {
                    // Skip our own modules and third-party overlay DLLs that also hook
                    // graphics APIs. Patching their GetProcAddress IAT causes them to
                    // receive our hook address as the "original" function, creating a
                    // mutual infinite recursion: our wrapper -> overlay hook -> our wrapper...
                    continue;
                }
                // Skip Streamline modules.  SL creates its own internal DXGI
                // factories during DllMain.  Patching their IAT causes CE to
                // wrap those factories and install Present hooks, which triggers
                // Steam's overlay to call Present on the SL worker thread where
                // Steam is uninitialized → null pointer crash at RIP=0.
                if (ce::overlay_compat::IsStreamlineFrameGenerationModulePath(szModName)) {
                    continue;
                }
                if (_stricmp(functionName, "nvapi_QueryInterface") == 0 &&
                    (ce::overlay_compat::IsStreamlineFrameGenerationModulePath(szModName) ||
                     ce::overlay_compat::IsFFXFrameGenerationModulePath(szModName))) {
                    continue;
                }
            } else if (targetFilter) {
                continue;
            }

            if (PatchIAT(modules[i], sourceModule, functionName, hookFunction, &orig)) {
                if (!firstOriginal && orig) {
                    firstOriginal = orig;
                }
                anyPatched = true;
            }
        }
    }

    // Also patch main exe
    if (!anyPatched) {
        void* orig = nullptr;
        anyPatched = PatchIAT(nullptr, sourceModule, functionName, hookFunction, &orig);
        if (anyPatched && orig) {
            firstOriginal = orig;
        }
    }

    if (outOriginal && firstOriginal) {
        *outOriginal = firstOriginal;
    }

    return anyPatched;
}

bool PatchIATAllModules(const char* sourceModule, const char* functionName, void* hookFunction, void** outOriginal) {
    return PatchIATAllModulesFiltered(sourceModule, functionName, hookFunction, outOriginal, nullptr);
}

bool RestoreIAT(HMODULE targetModule, const char* sourceModule, const char* functionName, void* originalFunction) {
    std::lock_guard<std::mutex> lock(g_PatchLock);

    for (auto it = g_PatchedEntries.begin(); it != g_PatchedEntries.end(); ++it) {
        if ((!targetModule || it->targetModule == targetModule) &&
            _stricmp(it->sourceModule.c_str(), sourceModule) == 0 &&
            it->functionName == functionName) {
            MEMORY_BASIC_INFORMATION memory = {};
            if (VirtualQuery(reinterpret_cast<const void*>(it->iatEntry), &memory, sizeof(memory)) != sizeof(memory) ||
                memory.State != MEM_COMMIT || memory.Type != MEM_IMAGE ||
                memory.AllocationBase != it->targetModule ||
                (memory.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
                WrapperLog("IAT: Dropping unavailable ownership record for %s!%s in module %p", sourceModule,
                           functionName, it->targetModule);
                g_PatchedEntries.erase(it);
                return true;
            }
            void* current = *it->iatEntry;
            if (current != it->hookFunction) {
                WrapperLog("IAT: Preserving foreign replacement %p for %s!%s in module %p (CE hook=%p)",
                           current, sourceModule, functionName, it->targetModule, it->hookFunction);
                g_PatchedEntries.erase(it);
                return true;
            }
            DWORD oldProtect;
            if (VirtualProtect(reinterpret_cast<void*>(it->iatEntry), sizeof(void*), PAGE_READWRITE, &oldProtect)) {
                void* restoreValue = originalFunction ? originalFunction : it->originalFunction;
                void* replaced = InterlockedCompareExchangePointer(reinterpret_cast<PVOID volatile*>(it->iatEntry),
                                                                   restoreValue, it->hookFunction);
                VirtualProtect(reinterpret_cast<void*>(it->iatEntry), sizeof(void*), oldProtect, &oldProtect);

                if (replaced != it->hookFunction) {
                    WrapperLog("IAT: Preserving concurrent replacement %p for %s!%s in module %p", replaced,
                               sourceModule, functionName, it->targetModule);
                }

                g_PatchedEntries.erase(it);
                return true;
            }
            break;
        }
    }

    return false;
}

bool RebindIATBaselinesTransaction(const std::vector<BaselineChange>& changes) {
    bool rollbackFailed = false;
    const bool rebound = detail::RunBaselineTransaction(changes, g_PatchLock, detail::WriteBaselineChange,
                                                        &rollbackFailed);
    if (rollbackFailed)
        HookLogImportant("IAT: migration rollback encountered a changed or unwritable slot; activation rejected");
    return rebound;
}

bool RebindIATBaseline(HMODULE targetModule, const char* sourceModule, const char* functionName, void* previousHook,
                       void* replacementBaseline) {
    if (!targetModule)
        targetModule = GetModuleHandle(nullptr);
    if (!sourceModule || !functionName || !replacementBaseline)
        return false;

    ModuleImportView importView;
    if (!GetModuleImportView(targetModule, &importView))
        return false;

    HMODULE source = ce::streamline_interposer_takeover::ResolveModuleByNameForRedirect(sourceModule);
    void* expectedFunction = source ? reinterpret_cast<void*>(GetProcAddress(source, functionName)) : nullptr;
    TrackedImportContext trackingContext{targetModule, sourceModule, functionName, previousHook};
    const detail::ImportEntryLookup lookup = detail::FindImportTableEntry(
        importView.imageBase, importView.imageSize, importView.directoryRva, importView.directorySize, sourceModule,
        functionName, expectedFunction, previousHook, &IsMemoryReadable, &LookupTrackedImport, &trackingContext);
    if (lookup.issue != detail::ImportTableIssue::None || !lookup.iatEntry)
        return false;

    auto* iatEntry = lookup.iatEntry;
    const auto currentFunction = reinterpret_cast<void*>(static_cast<uintptr_t>(iatEntry->u1.Function));
    if (currentFunction != previousHook && currentFunction != replacementBaseline &&
        IsForeignIATOwner(currentFunction, sourceModule, functionName)) {
        return false;
    }

    std::lock_guard<std::mutex> lock(g_PatchLock);
    bool stackedHookRemains = false;
    for (auto it = g_PatchedEntries.begin(); it != g_PatchedEntries.end();) {
        if (it->targetModule == targetModule && _stricmp(it->sourceModule.c_str(), sourceModule) == 0 &&
            it->functionName == functionName &&
            it->iatEntry == reinterpret_cast<void**>(&iatEntry->u1.Function)) {
            if (previousHook && it->hookFunction == previousHook) {
                it = g_PatchedEntries.erase(it);
                continue;
            }
            if (previousHook && it->originalFunction == previousHook) {
                it->originalFunction = replacementBaseline;
            }
            if (it->hookFunction == currentFunction) {
                stackedHookRemains = true;
            }
        }
        ++it;
    }

    if (currentFunction == replacementBaseline || stackedHookRemains)
        return true;

    DWORD oldProtect;
    if (!VirtualProtect(&iatEntry->u1.Function, sizeof(void*), PAGE_READWRITE, &oldProtect))
        return false;
    void* replaced = InterlockedCompareExchangePointer(reinterpret_cast<PVOID volatile*>(&iatEntry->u1.Function),
                                                       replacementBaseline, currentFunction);
    VirtualProtect(&iatEntry->u1.Function, sizeof(void*), oldProtect, &oldProtect);
    return replaced == currentFunction;
}

bool RebindIATBaselineAllModules(const char* sourceModule, const char* functionName, void* previousHook,
                                 void* replacementBaseline) {
    bool anyRebound = false;
    std::vector<HMODULE> modules;
    if (ce::EnumerateProcessModules(GetCurrentProcess(), modules)) {
        for (HMODULE mod : modules) {
            WCHAR szModName[MAX_PATH];
            if (GetModuleFileNameExW(GetCurrentProcess(), mod, szModName, MAX_PATH)) {
                std::wstring wsModName(szModName);
                if (wsModName.find(L"capture_hook") != std::wstring::npos ||
                    wsModName.find(L"d3d12_wrappers") != std::wstring::npos ||
                    ce::overlay_compat::IsThirdPartyOverlayModulePath(szModName) ||
                    IsNonSystemGraphicsProxyModulePath(szModName) ||
                    ce::overlay_compat::IsStreamlineFrameGenerationModulePath(szModName)) {
                    continue;
                }
            }
            if (RebindIATBaseline(mod, sourceModule, functionName, previousHook, replacementBaseline)) {
                anyRebound = true;
            }
        }
    }
    if (!anyRebound) {
        anyRebound = RebindIATBaseline(nullptr, sourceModule, functionName, previousHook, replacementBaseline);
    }
    return anyRebound;
}


// ============================================================================
// EAT Patching (for hooking exports)
// ============================================================================

bool PatchEAT(HMODULE exportingModule, const char* functionName, void* hookFunction, void** outOriginal) {
    DWORD exportSize = 0;
    auto exportDir = GetExportDirectory(exportingModule, &exportSize);
    if (!exportDir)
        return false;

    auto names = reinterpret_cast<DWORD*>(reinterpret_cast<BYTE*>(exportingModule) + exportDir->AddressOfNames);
    auto ordinals =
        reinterpret_cast<WORD*>(reinterpret_cast<BYTE*>(exportingModule) + exportDir->AddressOfNameOrdinals);
    auto functions = reinterpret_cast<DWORD*>(reinterpret_cast<BYTE*>(exportingModule) + exportDir->AddressOfFunctions);

    const auto image = ce::pe::LoadedImage::Open(exportingModule);
    if (!image) return false;
    const size_t nameBytes = strlen(functionName) + 1;
    for (DWORD i = 0; i < exportDir->NumberOfNames; ++i) {
        if (!image->Read<char>(names[i], nameBytes) || ordinals[i] >= exportDir->NumberOfFunctions) continue;
        auto name = reinterpret_cast<const char*>(reinterpret_cast<BYTE*>(exportingModule) + names[i]);

        if (strcmp(name, functionName) == 0) {
            DWORD funcRVA = functions[ordinals[i]];
            if (!image->Contains(funcRVA, 1)) return false;

            // Save original
            if (outOriginal) {
                *outOriginal = reinterpret_cast<void*>(reinterpret_cast<BYTE*>(exportingModule) + funcRVA);
            }

            // Calculate new RVA with bounds check.
            // hookFunction must be within the exporting module's address range.
            MODULEINFO modInfo = {};
            if (!GetModuleInformation(GetCurrentProcess(), exportingModule, &modInfo, sizeof(modInfo))) {
                WrapperLog("EAT: Failed to get module info for %s", functionName);
                break;
            }
            BYTE* modBase = reinterpret_cast<BYTE*>(exportingModule);
            BYTE* hookAddr = reinterpret_cast<BYTE*>(hookFunction);
            if (hookAddr < modBase || hookAddr >= modBase + modInfo.SizeOfImage) {
                WrapperLog("EAT: hookFunction %p outside exporting module range [%p, %p) for %s", hookFunction, modBase,
                           modBase + modInfo.SizeOfImage, functionName);
                break;
            }
            DWORD newRVA = static_cast<DWORD>(hookAddr - modBase);

            DWORD oldProtect;
            if (VirtualProtect(&functions[ordinals[i]], sizeof(DWORD), PAGE_READWRITE, &oldProtect)) {
                functions[ordinals[i]] = newRVA;
                VirtualProtect(&functions[ordinals[i]], sizeof(DWORD), oldProtect, &oldProtect);

                WrapperLog("EAT: Patched %s", functionName);
                return true;
            }
            break;
        }
    }

    return false;
}

}  // namespace IATHook
