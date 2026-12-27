/**
 * Minimal Inline Hook Implementation
 *
 * Installs and removes entry-point detours. The live-code writes themselves -
 * CE's entry patch and its restore, under thread quiescence - live in
 * inline_hook_entry_patch.cpp; this unit owns the bookkeeping around them. The
 * instruction decoder lives in inline_hook_lde.cpp, the trampoline pool and
 * relocation helpers in inline_hook_trampoline.cpp, and the deep/bypass variants
 * in inline_hook_deep.cpp.
 */

#include "inline_hook.h"
#include "inline_hook_internal.h"
#include "inline_hook_lde.h"
#include "inline_hook_policy.h"
#include "hook_patch_transaction.h"

#include <windows.h>
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>
#include "hook/runtime/hook_common.h"
#include "module_pin.h"
#include "hook/overlay/overlay_compat.h"
#include "common/logging/log_meter.h"
#include "departed_hook_targets.h"

namespace InlineHook {

static void* ResolveExternalEntryJump(const uint8_t* code, bool is64bit) {
    if (!ce::inline_hook_policy::IsPrependChainableEntryJump(code[0], code[1], is64bit))
        return nullptr;
    uintptr_t target = 0;
    if (code[0] == 0xE9) {
        int32_t displacement = 0;
        memcpy(&displacement, code + 1, sizeof(displacement));
        target = reinterpret_cast<uintptr_t>(code + 5) + displacement;
    } else if (is64bit && code[0] == 0xFF && code[1] == 0x25) {
        int32_t displacement = 0;
        memcpy(&displacement, code + 2, sizeof(displacement));
        const uintptr_t pointerAddress = reinterpret_cast<uintptr_t>(code + 6) + displacement;
        MEMORY_BASIC_INFORMATION pointerMemory = {};
        if (VirtualQuery(reinterpret_cast<void*>(pointerAddress), &pointerMemory, sizeof(pointerMemory)) == 0 ||
            pointerMemory.State != MEM_COMMIT || (pointerMemory.Protect & (PAGE_NOACCESS | PAGE_GUARD))) {
            return nullptr;
        }
        memcpy(&target, reinterpret_cast<const void*>(pointerAddress), sizeof(target));
    }

    MEMORY_BASIC_INFORMATION targetMemory = {};
    if (!target || VirtualQuery(reinterpret_cast<void*>(target), &targetMemory, sizeof(targetMemory)) == 0 ||
        targetMemory.State != MEM_COMMIT ||
        !(targetMemory.Protect &
          (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))) {
        return nullptr;
    }
    return reinterpret_cast<void*>(target);
}

// The first module-backed handler behind an entry jump, for attribution only: a Detours-style
// relay lives in private memory and forwards once more through FF 25.
static void* ResolveEntryJumpHandler(void* jumpTarget, bool is64bit, char* ownerPath, size_t ownerPathSize) {
    void* handler = jumpTarget;
    for (int hop = 0; handler && hop < 4; ++hop) {
        if (ce::overlay_compat::TryGetModulePathFromCodeAddress(handler, ownerPath, ownerPathSize)) {
            return handler;
        }
        if (!ce::module_pin::IsReadableCode(handler, 6)) {
            break;
        }
        handler = ResolveExternalEntryJump(static_cast<const uint8_t*>(handler), is64bit);
    }
    return nullptr;
}

// Who owns the chainable jump at `target`: compared against the module image on disk, so a
// module's own tail jump is not mistaken for another component's patch.
static ce::inline_hook_policy::EntryJumpOwner ClassifyLiveEntryJump(void* target, const uint8_t* code, bool is64bit,
                                                                    bool* pristineKnownOut) {
    uint8_t pristine[8] = {};
    const bool pristineKnown = ReadOrigBytesFromDisk(target, pristine, static_cast<int>(sizeof(pristine)), nullptr);
    *pristineKnownOut = pristineKnown;
    return ce::inline_hook_policy::ClassifyEntryJumpOwner(code, pristineKnown ? pristine : nullptr, is64bit);
}

bool HasForeignEntryHook(void* target) {
    if (!target || !ce::module_pin::IsReadableCode(target, 8))
        return false;
    bool pristineKnown = false;
#ifdef _WIN64
    constexpr bool is64bit = true;
#else
    constexpr bool is64bit = false;
#endif
    if (!IsAlreadyHooked(static_cast<const uint8_t*>(target), is64bit))
        return false;
    return ClassifyLiveEntryJump(target, static_cast<const uint8_t*>(target), is64bit, &pristineKnown) ==
           ce::inline_hook_policy::EntryJumpOwner::kForeign && pristineKnown;
}

static ce::inline_hook::DepartedHookTargets s_departedTargets;

void NoteImageUnloaded(const void* base, size_t size) {
    if (base && size != 0)
        s_departedTargets.NoteImageUnloaded(base, size);
}

// Drops the record of a hook whose image was unloaded, once another image is mapped at its address. An unload can be
// reported for an image that stays mapped: CE's bytes are then still there, possibly below another component's patch
// that forwards to them, and the record stays.
void DropRecordOfDepartedImageLocked(void* target) {
    const auto record = std::find_if(g_hooks.begin(), g_hooks.end(), [target](const HookEntry& hook) {
        return hook.target == target && hook.installed;
    });
    if (record == g_hooks.end() || !s_departedTargets.HasDeparted(target) ||
        !ce::module_pin::IsReadableCode(target, PATCH_SIZE) || InstalledEntryBytesMatch(*record))
        return;
#ifdef _WIN64
    constexpr bool is64bit = true;
#else
    constexpr bool is64bit = false;
#endif
    const auto* code = static_cast<const uint8_t*>(target);
    bool pristineKnown = false;
    if (IsAlreadyHooked(code, is64bit) &&
        (ClassifyLiveEntryJump(target, code, is64bit, &pristineKnown) != ce::inline_hook_policy::EntryJumpOwner::kModule ||
         !pristineKnown))
        return;
    HookLogImportant("InlineHook: %p was reloaded since CE hooked it - dropping the old image's record (tramp=%p)",
                     target, record->trampoline);
    g_hooks.erase(record);
}

static bool InstallImpl(void* target, void* detour, void** outTrampoline, TrampolinePublisher publisher,
                        void* publisherContext, bool hookMutexAlreadyHeld = false,
                        size_t* preparedHookIndex = nullptr,
                        ForeignEntryPolicy foreignEntry = ForeignEntryPolicy::kPrepend,
                        bool* leftToForeignOwner = nullptr) {
    __attribute__((format(printf, 1, 2))) void (*const LogDirect)(const char*, ...) = &HookLog;

    // Every install logs one summary line (or its failure). Per-instruction relocation detail is
    // valuable for the first few installs only, so it is metered: the first 4 installs, then every
    // 100th as a heartbeat.
    static std::atomic<int> s_traceDetailHookCount{0};
    const bool fullHookTrace = HookTraceLoggingEnabled() &&
                               ce::log_meter::ShouldLogCadence(static_cast<uint32_t>(
                                                                   s_traceDetailHookCount.fetch_add(1, std::memory_order_relaxed) + 1),
                                                               4, 100);

    if (!target || !detour || !outTrampoline || target == detour) {
        LogDirect("FAILED: invalid hook parameter (target=%p detour=%p out=%p)", target, detour, outTrampoline);
        return false;
    }
    *outTrampoline = nullptr;

    std::unique_lock<std::mutex> lock(g_hookMutex, std::defer_lock);
    if (!hookMutexAlreadyHeld)
        lock.lock();

    // A batch holds indices into g_hooks while it prepares, so it drops these records itself before the first one.
    if (!preparedHookIndex)
        DropRecordOfDepartedImageLocked(target);

    // Check if already hooked
    for (auto& h : g_hooks) {
        if (h.target == target && !h.installed) {
            LogDirect("FAILED: Target %p is already part of the active hook preparation batch", target);
            return false;
        }
        if (h.target == target && h.installed) {
            if (h.detour != detour) {
                HookLogImportant(
                    "InlineHook: Refused conflicting detour for CE-owned target %p (installed=%p requested=%p)",
                    target, h.detour, detour);
                return false;
            }

            static std::atomic<uint32_t> s_duplicateInstallCount{0};
            const uint32_t duplicateCount =
                s_duplicateInstallCount.fetch_add(1, std::memory_order_relaxed) + 1;
            if (ce::log_meter::ShouldLogCadence(duplicateCount, 4, 300)) {
                HookLog(
                    "InlineHook: Identical install request already owned by CE target=%p detour=%p live=%d "
                    "repeat=%u",
                    target, detour, InstalledEntryBytesMatch(h) ? 1 : 0, duplicateCount);
            }
            return false;
        }
    }

    // Never decode a prolog that cannot be read. Targets arrive from every hook
    // family, including Streamline/NGX/FFX plugins that the FG paths genuinely
    // load and unload, so this deliberately validates rather than pins: pinning
    // is reserved for the named D3D/DXGI runtime modules whose export addresses
    // CE caches for the process lifetime (see common/module_pin.h).
    if (!ce::module_pin::IsReadableCode(target, PATCH_SIZE)) {
        HookLogImportant("InlineHook: Refused target %p - not readable executable memory", target);
        return false;
    }

#ifdef _WIN64
    bool is64bit = true;
#else
    bool is64bit = false;
#endif

    // If another component owns a conventional entry jump, prepend CE at the
    // real export entry and make our trampoline forward to that exact jump
    // target. Never decode or patch inside the foreign detour body.
    const uint8_t* code = (const uint8_t*)target;

    if (IsAlreadyHooked(code, is64bit)) {
        void* chainedEntry = ResolveExternalEntryJump(code, is64bit);
        if (!chainedEntry) {
            HookLog("InlineHook: Existing entry patch at %p is not a chainable E9/FF25 jump", target);
            return false;
        }
        if (foreignEntry == ForeignEntryPolicy::kLeaveToOwner) {
            bool pristineKnown = false;
            const auto owner = ClassifyLiveEntryJump(target, code, is64bit, &pristineKnown);
            if (ce::inline_hook_policy::ShouldLeaveEntryToForeignOwner(foreignEntry, owner)) {
                char ownerPath[MAX_PATH] = {};
                void* handler = ResolveEntryJumpHandler(chainedEntry, is64bit, ownerPath, sizeof(ownerPath));
                HookLogImportant(
                    "InlineHook: Left %p to the component that patched its entry (entry=%02X%02X%02X%02X%02X "
                    "jump=%p handler=%p owner=%s pristineKnown=%d) - CE writes nothing there",
                    target, code[0], code[1], code[2], code[3], code[4], chainedEntry, handler,
                    ownerPath[0] ? ownerPath : "unmapped-code", pristineKnown ? 1 : 0);
                if (leftToForeignOwner) {
                    *leftToForeignOwner = true;
                }
                return false;
            }
        }

        uint8_t* trampoline = GetTrampolineSlot(target);
        if (!trampoline) {
            return false;
        }
        if (!WriteJump(trampoline, chainedEntry)) {
            AbandonCurrentTrampoline();
            return false;
        }
#ifdef _WIN64
        // A Detours/RTSS E9 trampoline can resume at target+5. Keep every byte
        // after that existing jump intact: put CE's absolute jump in the same
        // near RX page and claim only five bytes at the export entry.
        uint8_t* prependTarget = trampoline + TRAMPOLINE_ALIGNMENT;
        if (!WriteJump(prependTarget, detour)) {
            AbandonCurrentTrampoline();
            return false;
        }
        const int64_t relayDisplacement =
            static_cast<int64_t>(reinterpret_cast<uintptr_t>(prependTarget)) -
            static_cast<int64_t>(reinterpret_cast<uintptr_t>(target) +
                                 ce::inline_hook_policy::kExternalPrependPatchSize);
        if (relayDisplacement < INT32_MIN || relayDisplacement > INT32_MAX) {
            AbandonCurrentTrampoline();
            HookLogImportant("InlineHook: Could not allocate a near relay for external entry at %p", target);
            return false;
        }
        const size_t trampolineBytes = TRAMPOLINE_ALIGNMENT + PATCH_SIZE;
#else
        void* prependTarget = detour;
        const size_t trampolineBytes = PATCH_SIZE;
#endif
        if (!FinalizeCurrentTrampoline(trampoline, trampolineBytes)) {
            return false;
        }

        s_departedTargets.NoteHooked(target);
        HookEntry entry = {};
        entry.target = target;
        entry.detour = detour;
        entry.patchDestination = prependTarget;
        entry.trampoline = trampoline;
        entry.patchSize = ce::inline_hook_policy::kExternalPrependPatchSize;
        entry.chainedEntry = chainedEntry;
        memcpy(entry.origBytes, code, entry.patchSize);
        try {
            g_hooks.push_back(entry);
        } catch (...) {
            HookLogImportant("InlineHook: Could not allocate ownership record for target %p", target);
            ReleaseSealedTrampoline(trampoline);
            return false;
        }
        *outTrampoline = trampoline;
        if (publisher) {
            publisher(trampoline, publisherContext);
        }

        if (preparedHookIndex) {
            *preparedHookIndex = g_hooks.size() - 1;
            return true;
        }

        if (!WriteOwnedEntryPatch(target, prependTarget, entry.patchSize, entry.origBytes,
                                  g_hooks.back().installedBytes)) {
            if (publisher) {
                publisher(nullptr, publisherContext);
                HookLogImportant("InlineHook: Retaining rolled-back published trampoline %p", trampoline);
            } else {
                ReleaseSealedTrampoline(trampoline);
            }
            *outTrampoline = nullptr;
            g_hooks.pop_back();
            return false;
        }

        g_hooks.back().installed = true;

        char ownerPath[MAX_PATH] = {};
        ce::overlay_compat::TryGetModulePathFromCodeAddress(chainedEntry, ownerPath, sizeof(ownerPath));
        HookLogImportant(
            "InlineHook: Prepended CE at %p while preserving external entry %p (owner=%s recognizedOverlay=%d)",
            target, chainedEntry, ownerPath[0] ? ownerPath : "unknown",
            ce::overlay_compat::IsThirdPartyOverlayModulePath(ownerPath) ? 1 : 0);
        return true;
    }

    // Determine how many bytes to copy (must be >= PATCH_SIZE on instruction
    // boundary)
    int copySize = 0;
    while (copySize < PATCH_SIZE) {
        int len = GetInstructionLength(code + copySize, is64bit);
        if (len == 0) {
            HookLog(
                "InlineHook: Failed to decode instruction at %p+%d "
                "(byte=0x%02X)",
                target, copySize, code[copySize]);
            return false;
        }
        copySize += len;
    }

    // The relocated prolog bytes, for the summary line (one hex string, never one line per byte).
    auto formatHex = [](char* out, size_t outSize, const uint8_t* bytes, int count) {
        size_t used = 0;
        out[0] = '\0';
        for (int i = 0; i < count && used + 3 < outSize; i++)
            used += static_cast<size_t>(snprintf(out + used, outSize - used, "%02X", bytes[i]));
    };
    char bytesStr[40] = {};
    formatHex(bytesStr, sizeof(bytesStr), code, copySize < 16 ? copySize : 16);

    uint8_t* trampoline = GetTrampolineSlot(target);
    if (!trampoline) {
        HookLogImportant("InlineHook: Failed to allocate a trampoline for %p", target);
        return false;
    }

    // Copy original instructions to trampoline, fixing up RIP-relative refs
    int trampolineOffset = 0;
    int srcOffset = 0;
    // For CALL rel32→absolute: write FF 15 [placeholder] now, patch displacement after loop.
    uintptr_t pendingAbsCallTarget = 0;
    bool hasPendingAbsCall = false;
    int pendingCallInstrOffset = -1;  // trampoline offset where the FF 15 CALL was written
    while (srcOffset < copySize) {
        int instrLen = GetInstructionLength(code + srcOffset, is64bit);

        if (fullHookTrace) {
            char instrStr[20] = {};
            formatHex(instrStr, sizeof(instrStr), code + srcOffset, instrLen < 8 ? instrLen : 8);
            HookLog("InlineHook: %p copy +%d len=%d bytes=%s", target, srcOffset, instrLen, instrStr);
        }

        const auto shortBranchResult = TryRelocateExternalShortControlTransfer(
            code + srcOffset, reinterpret_cast<uintptr_t>(code + srcOffset), instrLen,
            reinterpret_cast<uintptr_t>(code), copySize, trampoline, &trampolineOffset, is64bit, "InlineHook");
        if (shortBranchResult == ShortControlRelocationResult::kFailed) {
            AbandonCurrentTrampoline();
            return false;
        }
        if (shortBranchResult == ShortControlRelocationResult::kHandled) {
            srcOffset += instrLen;
            continue;
        }

        memcpy(trampoline + trampolineOffset, code + srcOffset, instrLen);

        // Fix up RIP-relative addressing
        int dispOff = GetRipRelativeDispOffset(code + srcOffset, instrLen, is64bit);
        if (dispOff >= 0) {
            // Read original displacement
            int32_t origDisp;
            memcpy(&origDisp, code + srcOffset + dispOff, 4);

            // Calculate absolute target address
            // RIP-relative: target = instruction_end + displacement
            uintptr_t absTarget = (uintptr_t)(code + srcOffset + instrLen) + origDisp;

            // Calculate new displacement from trampoline position
            uintptr_t newInstrEnd = (uintptr_t)(trampoline + trampolineOffset + instrLen);
            int64_t newDisp = (int64_t)absTarget - (int64_t)newInstrEnd;

            if (fullHookTrace) {
                HookLog(
                    "InlineHook: PC-relative fixup at srcOff=%d, dispOff=%d, "
                    "origDisp=0x%08X, absTarget=%p, newInstrEnd=%p, newDisp=0x%08llX",
                    srcOffset, dispOff, (unsigned)origDisp, (void*)absTarget, (void*)newInstrEnd, (long long)newDisp);
            }

            if (newDisp > INT32_MAX || newDisp < INT32_MIN) {
                // Check if this is a JMP rel32 (0xE9) or CALL rel32 (0xE8) that we can convert to absolute
                uint8_t opcode = code[srcOffset];
                if (opcode == 0xE9 || opcode == 0xE8) {
                    HookLog("InlineHook: Converting %s rel32 to absolute at offset %d (target=%p)",
                            opcode == 0xE9 ? "JMP" : "CALL", srcOffset, (void*)absTarget);

                    if (opcode == 0xE9) {
                        // JMP: FF 25 00 00 00 00 [8-byte address] (14 bytes).
                        // Never returns, so pointer-after-instruction layout is fine.
                        trampoline[trampolineOffset] = 0xFF;
                        trampoline[trampolineOffset + 1] = 0x25;
                        trampoline[trampolineOffset + 2] = 0x00;
                        trampoline[trampolineOffset + 3] = 0x00;
                        trampoline[trampolineOffset + 4] = 0x00;
                        trampoline[trampolineOffset + 5] = 0x00;
                        memcpy(trampoline + trampolineOffset + 6, &absTarget, 8);
                        trampolineOffset += 14;
                    } else {
                        // CALL: write FF 15 with a placeholder displacement; we patch the
                        // real disp AFTER the loop+WriteJump when we know the ptr location.
                        // Return address = trampolineOffset+6 (post-fetch RIP).
                        // Ptr is written after WriteJump; disp is patched at that point.
                        pendingCallInstrOffset = trampolineOffset;
                        trampoline[trampolineOffset] = 0xFF;
                        trampoline[trampolineOffset + 1] = 0x15;
                        trampoline[trampolineOffset + 2] = 0;  // placeholder
                        trampoline[trampolineOffset + 3] = 0;
                        trampoline[trampolineOffset + 4] = 0;
                        trampoline[trampolineOffset + 5] = 0;
                        trampolineOffset += 6;  // only the CALL instruction; pointer written later
                        pendingAbsCallTarget = absTarget;
                        hasPendingAbsCall = true;
                    }
                    srcOffset += instrLen;
                    continue;  // Skip the normal fixup path
                }

                HookLog("InlineHook: RIP-relative fixup out of range at %p+%d (opcode=0x%02X)", target, srcOffset,
                        opcode);
                AbandonCurrentTrampoline();
                return false;
            }

            int32_t newDisp32 = (int32_t)newDisp;
            memcpy(trampoline + trampolineOffset + dispOff, &newDisp32, 4);
        }

        trampolineOffset += instrLen;
        srcOffset += instrLen;
    }

    // Add jump back to original function after the patched area
    void* jumpTarget = (void*)(code + copySize);
    const int jumpBackOffset = trampolineOffset;
    if (!WriteJump(trampoline + trampolineOffset, jumpTarget)) {
        AbandonCurrentTrampoline();
        return false;
    }
    trampolineOffset += PATCH_SIZE;

    // If a CALL rel32→absolute was converted, its target pointer goes here
    // (after the WriteJump), so the CALL return address correctly falls through
    // to the WriteJump continuation above.
    if (hasPendingAbsCall) {
        // Ptr lands here (after WriteJump). Patch the displacement back into the
        // FF 15 instruction: disp = ptrOffset - returnAddrOffset
        //   returnAddr = trampoline + pendingCallInstrOffset + 6  (post-fetch RIP)
        //   ptrOffset   = trampoline + trampolineOffset
        int32_t disp = trampolineOffset - (pendingCallInstrOffset + 6);
        memcpy(trampoline + pendingCallInstrOffset + 2, &disp, 4);
        memcpy(trampoline + trampolineOffset, &pendingAbsCallTarget, 8);
        trampolineOffset += 8;
    }

    if (fullHookTrace) {
        char trampolineStr[72] = {};
        formatHex(trampolineStr, sizeof(trampolineStr), trampoline, trampolineOffset < 32 ? trampolineOffset : 32);
        HookLog("InlineHook: %p trampoline %d bytes=%s", target, trampolineOffset, trampolineStr);
    }

    // Seal the private page RX and, under CFG, make this 16-byte-aligned entry
    // the page's only valid indirect-call target before patching live code.
    if (!FinalizeCurrentTrampoline(trampoline, static_cast<size_t>(trampolineOffset))) {
        HookLog("InlineHook: Trampoline RX/CFG finalization failed for %p", target);
        return false;
    }

    // Save original bytes
    s_departedTargets.NoteHooked(target);
    HookEntry entry = {};
    entry.target = target;
    entry.detour = detour;
    entry.patchDestination = detour;
    entry.trampoline = trampoline;
    entry.patchSize = copySize;
    entry.installed = false;
    memcpy(entry.origBytes, code, copySize);

    try {
        g_hooks.push_back(entry);
    } catch (...) {
        LogDirect("FAILED: Could not allocate ownership record for target %p", target);
        ReleaseSealedTrampoline(trampoline);
        return false;
    }

    *outTrampoline = trampoline;
    if (publisher) {
        // Publish the only safe bypass before any thread can observe the live
        // detour. Publication is harmless while the original entry remains
        // unpatched and closes the installer-return race for fatal hooks.
        publisher(trampoline, publisherContext);
    }

    if (preparedHookIndex) {
        *preparedHookIndex = g_hooks.size() - 1;
        HookLog("InlineHook: Prepared %p -> %p tramp=%p patch=%d entry=%s jmpBack=+%d%s (batch commits it)", target,
                detour, trampoline, copySize, bytesStr, jumpBackOffset, hasPendingAbsCall ? " absCall" : "");
        return true;
    }

    if (!WriteOwnedEntryPatch(target, detour, copySize, entry.origBytes, g_hooks.back().installedBytes)) {
        LogDirect("FAILED: Could not safely patch target %p", target);
        if (publisher) {
            publisher(nullptr, publisherContext);
            HookLogImportant("InlineHook: Retaining rolled-back published trampoline %p", trampoline);
        } else {
            ReleaseSealedTrampoline(trampoline);
        }
        *outTrampoline = nullptr;
        g_hooks.pop_back();
        return false;
    }

    g_hooks.back().installed = true;

    HookLog("InlineHook: Installed %p -> %p tramp=%p patch=%d entry=%s jmpBack=+%d%s", target, detour, trampoline,
            copySize, bytesStr, jumpBackOffset, hasPendingAbsCall ? " absCall" : "");
    return true;
}

bool Install(void* target, void* detour, void** outTrampoline) {
    return InstallImpl(target, detour, outTrampoline, nullptr, nullptr);
}

bool InstallPublished(void* target, void* detour, void** outTrampoline, TrampolinePublisher publisher,
                      void* publisherContext) {
    if (!publisher) {
        return false;
    }
    return InstallImpl(target, detour, outTrampoline, publisher, publisherContext);
}

bool InstallPublishedSpec(PublishedHookSpec* hook) {
    if (!hook || !hook->outTrampoline || !hook->publisher) {
        return false;
    }
    hook->leftToForeignOwner = false;
    hook->installed = InstallImpl(hook->target, hook->detour, hook->outTrampoline, hook->publisher,
                                  hook->publisherContext, false, nullptr, hook->foreignEntry,
                                  &hook->leftToForeignOwner);
    return hook->installed;
}

bool PreparePublishedHookLocked(PublishedHookSpec* hook, size_t* hookIndex) {
    if (!hook || !hookIndex || !hook->outTrampoline || !hook->publisher) {
        return false;
    }
    hook->installed = false;
    hook->leftToForeignOwner = false;
    *hook->outTrampoline = nullptr;
    *hookIndex = static_cast<size_t>(-1);
    for (const auto& installedHook : g_hooks) {
        if (installedHook.target == hook->target && installedHook.detour == hook->detour &&
            installedHook.installed && InstalledEntryBytesMatch(installedHook)) {
            *hook->outTrampoline = installedHook.trampoline;
            hook->publisher(installedHook.trampoline, hook->publisherContext);
            hook->installed = true;
            return true;
        }
    }
    return InstallImpl(hook->target, hook->detour, hook->outTrampoline, hook->publisher,
                       hook->publisherContext, true, hookIndex, hook->foreignEntry, &hook->leftToForeignOwner);
}

bool TryGetInstalledTrampoline(void* target, void* detour, void** outTrampoline) {
    if (outTrampoline) {
        *outTrampoline = nullptr;
    }
    if (!target || !detour || !outTrampoline) {
        return false;
    }

    std::lock_guard<std::mutex> lock(g_hookMutex);
    for (const auto& h : g_hooks) {
        if (h.target == target && h.detour == detour && h.installed && InstalledEntryBytesMatch(h)) {
            *outTrampoline = h.trampoline;
            return h.trampoline != nullptr;
        }
    }
    return false;
}

bool IsInstalledEntryPatchIntact(void* target, void** currentJumpTargetOut) {
    if (currentJumpTargetOut) {
        *currentJumpTargetOut = nullptr;
    }
    if (!target) {
        return false;
    }

    std::lock_guard<std::mutex> lock(g_hookMutex);
    for (const auto& h : g_hooks) {
        if (h.target != target || !h.installed) {
            continue;
        }
        if (InstalledEntryBytesMatch(h)) {
            return true;
        }
#ifdef _WIN64
        constexpr bool is64bit = true;
#else
        constexpr bool is64bit = false;
#endif
        if (currentJumpTargetOut) {
            *currentJumpTargetOut = ResolveExternalEntryJump(static_cast<const uint8_t*>(target), is64bit);
        }
        return false;
    }
    return false;
}

bool GetChainedForward(void* target, void** chainedEntryOut) {
    if (chainedEntryOut) {
        *chainedEntryOut = nullptr;
    }
    if (!target || !chainedEntryOut) {
        return false;
    }

    std::lock_guard<std::mutex> lock(g_hookMutex);
    for (const auto& h : g_hooks) {
        if (h.target == target && h.installed && h.chainedEntry) {
            *chainedEntryOut = h.chainedEntry;
            return true;
        }
    }
    return false;
}

void NoteChainedForwardModuleUnload() {
    s_chainedForwardEpoch.fetch_add(1, std::memory_order_relaxed);
}

uint64_t ChainedForwardEpoch() {
    return s_chainedForwardEpoch.load(std::memory_order_acquire);
}

ce::inline_hook_policy::ChainedForwardState ChainedForwardStatus(void* target, const void* chainedEntry) {
    if (!target || !chainedEntry) {
        return ce::inline_hook_policy::ChainedForwardState::kNone;
    }
    // The component's bytes first: an unloaded image leaves the region MEM_FREE, which is exactly the
    // state that made every chained submit fault on Strange Brigade DX12 (20261201_220607).
    const bool readable = ce::module_pin::IsReadableCode(chainedEntry, 1);
    // Then CE's own prepended bytes. A component that unhooks itself puts the module's entry back,
    // which takes CE's five bytes with it - its handler is then not a reachable state any more.
    const bool prependedIntact = readable && IsInstalledEntryPatchIntact(target, nullptr);
    return ce::inline_hook_policy::ClassifyChainedForward(true, readable, prependedIntact);
}

bool Remove(void* target) {
    if (!target)
        return false;

    std::lock_guard<std::mutex> lock(g_hookMutex);

    for (auto& h : g_hooks) {
        if (h.target == target && h.installed) {
            if (!OwnsInstalledEntryBytes(h)) {
                HookLogImportant(
                    "InlineHook: Preserving foreign replacement at %p and retaining CE chain ownership",
                    target);
                return true;
            }
            if (RestoreOwnedEntryPatch(h)) {
                h.installed = false;
                HookLog("InlineHook: Removed hook at %p", target);
                return true;
            }
            if (!OwnsInstalledEntryBytes(h)) {
                HookLogImportant(
                    "InlineHook: Preserving concurrent foreign replacement at %p and retaining CE chain ownership",
                    target);
                return true;
            }
            HookLog(
                "InlineHook: Failed to quiesce peer threads while removing hook at %p; leaving it installed", target);
            return false;
        }
    }

    HookLog("InlineHook: No hook found at %p", target);
    return false;
}

void ForgetUnloadedHook(void* target) {
    if (!target)
        return;
    std::lock_guard<std::mutex> lock(g_hookMutex);
    const size_t before = g_hooks.size();
    g_hooks.erase(std::remove_if(g_hooks.begin(), g_hooks.end(),
                                 [target](const HookEntry& hook) { return hook.target == target; }),
                  g_hooks.end());
    if (g_hooks.size() != before)
        HookLog("InlineHook: Forgot %zu record(s) of unloaded target %p", before - g_hooks.size(), target);
}

void RemoveAll() {
    std::lock_guard<std::mutex> lock(g_hookMutex);

    HookLog("InlineHook::RemoveAll() called - removing %zu hooks", g_hooks.size());

    for (auto& h : g_hooks) {
        if (h.installed) {
            if (!OwnsInstalledEntryBytes(h)) {
                HookLogImportant(
                    "InlineHook: RemoveAll preserved foreign replacement at %p and retained CE chain ownership",
                    h.target);
                continue;
            }
            if (RestoreOwnedEntryPatch(h))
                h.installed = false;
            else if (!OwnsInstalledEntryBytes(h)) {
                HookLogImportant(
                    "InlineHook: RemoveAll preserved concurrent foreign replacement at %p and retained chain state",
                    h.target);
            } else
                HookLog("InlineHook: RemoveAll could not safely quiesce %p; leaving CE hook installed", h.target);
        }
    }
    g_hooks.erase(std::remove_if(g_hooks.begin(), g_hooks.end(),
                                 [](const HookEntry& hook) { return !hook.installed; }),
                  g_hooks.end());

    RemoveAllDeepHooksLocked();

    HookLog("InlineHook::RemoveAll() - retaining %zu trampoline pools for foreign saved-chain safety",
            g_trampolinePools.size());
}

}  // namespace InlineHook
