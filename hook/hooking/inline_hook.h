/**
 * Minimal Inline Hook (Trampoline-based Detour)
 *
 * Patches the first bytes of a target function to jump to a detour,
 * and creates a trampoline that executes the original instructions.
 *
 * Unlike VTable hooks, the trampoline truly bypasses the hook -
 * calling through it will NEVER re-enter the detour. This solves
 * the infinite re-entry problem with DXGI Present vtable hooks.
 *
 * Supports x64 (14-byte absolute JMP) and x86 (5-byte relative JMP).
 */

#pragma once

#include "hook_patch_transaction.h"
#include "inline_hook_policy.h"

#include <windows.h>
#include <cstddef>
#include <cstdint>

namespace InlineHook {

using TrampolinePublisher = void (*)(void* trampoline, void* context);
using ce::inline_hook_policy::ForeignEntryPolicy;

struct PublishedHookSpec {
    void* target = nullptr;
    void* detour = nullptr;
    void** outTrampoline = nullptr;
    TrampolinePublisher publisher = nullptr;
    void* publisherContext = nullptr;
    bool installed = false;
    ForeignEntryPolicy foreignEntry = ForeignEntryPolicy::kPrepend;
    // Set when kLeaveToOwner refused the target: its entry is another component's patch and
    // CE wrote nothing there.
    bool leftToForeignOwner = false;
};

// Prepare every trampoline while peer threads are running, then suspend them
// once to validate and commit all related entry patches. A failed group
// quiescence falls back to the ordinary per-target transaction without
// weakening exact-byte/IP ownership checks. Returns the installed count and
// records each result in PublishedHookSpec::installed (and leftToForeignOwner).
size_t InstallPublishedBatch(PublishedHookSpec* hooks, size_t count);

// Install an inline hook on the target function.
// - target: address of the function to hook
// - detour: address of the detour function
// - outTrampoline: receives a pointer to the trampoline (call this to invoke
//   the original function without re-entering the detour)
// Returns true on success.
bool Install(void* target, void* detour, void** outTrampoline);

// Install while publishing the callable trampoline before the target becomes
// live. The publisher receives nullptr if installation fails after publication.
// This is intended for hooks that may run concurrently during bootstrap.
bool InstallPublished(void* target, void* detour, void** outTrampoline, TrampolinePublisher publisher,
                      void* publisherContext);

// Recover the callable predecessor for an identical hook that is still live.
// Streamline can report a DLL unload while the image remains mapped, clear its
// feature-level slots, and then immediately rediscover the same exports. This
// read-only query lets that layer reconcile with CE's retained low-level hook
// instead of repeatedly treating the idempotent install as a failure.
bool TryGetInstalledTrampoline(void* target, void* detour, void** outTrampoline);

// Remove a previously installed inline hook, restoring the original bytes.
// - target: the same target address passed to Install()
// Returns true on success.
bool Remove(void* target);

// Remove all installed hooks that CE still owns. Trampolines remain resident so
// foreign injectors that saved CE chain addresses cannot call freed code.
void RemoveAll();

// Install a deep hook that fully wraps a function past an external JMP patch.
// When another component (e.g. Streamline) hooks a function at byte 0 with a
// JMP and uses a saved trampoline for internal calls (bypassing our normal
// hook), this patches the function body at the resume offset to redirect ALL
// callers to wrapperFn — including those using saved trampolines.
//
// The wrapperFn must have the exact same calling convention and signature as
// the target function. It receives all original parameters and should call the
// returned trampoline to invoke the real function.
//
// Requirements: the original bytes [0, resumeOffset) must all be PUSH
// instructions (standard function prolog). The hook undoes these pushes and
// redirects to wrapperFn, which calls the original via the returned trampoline.
//
// - target: address of the function (must have a JMP at byte 0)
// - wrapperFn: replacement function with same signature as target
// Returns trampoline to call original function, or nullptr on failure.
// `minimumExternalPatchSize` covers targets whose entry patch is not observable at this
// instant: tools like RTSS restore the original bytes, call through, and re-patch on every
// call, so byte 0 reads clean roughly half the time (session 20260812_150918: the caller had
// just seen the E9, the deep install a moment later read 0x48 and refused). Pass the size the
// caller observed - or the largest form CE recognizes when it saw none - and the body patch is
// placed past it regardless of what byte 0 reads right now. A too-large value is safe (the
// foreign trampoline resumes below CE's patch and still reaches it); a too-small one is not,
// so an unknown patch must use the conservative maximum. 0 keeps the strict behavior of
// refusing a target with no observable foreign jump.
void* InstallDeepHook(void* target, void* wrapperFn, int minimumExternalPatchSize = 0);

// Deep-hook variant that publishes its callable trampoline before the live
// body patch becomes observable. The publisher receives nullptr if the patch
// fails after publication.
// Why the last deep-hook install refused. Lets a caller retry a transient
// thread-creation race instead of latching a fallback for the whole session.
ce::hook_patch::QuiesceFailure GetLastDeepHookQuiesceFailure();
void SetLastDeepHookQuiesceFailure(ce::hook_patch::QuiesceFailure failure);

// integerArgumentCount describes the wrapper's Windows x64 signature. Values below four allow verified scratch
// writes to unused volatile argument registers; the default preserves the conservative prologue policy.
void* InstallDeepHookPublished(
    void* target, void* wrapperFn, TrampolinePublisher publisher, void* publisherContext,
    int minimumExternalPatchSize = 0,
    ce::hook_patch::UnstableSnapshotPolicy unstablePolicy = ce::hook_patch::UnstableSnapshotPolicy::kRefuse,
    unsigned integerArgumentCount = 4);

// InstallDeepHookPublished with the shared transient-race retry (deep_hook_retry.h): up to
// kDeepHookInstallAttempts, the last accepting an unstable snapshot. `logPrefix`/`method` name
// the caller in the retry and outcome lines.
void* InstallDeepHookPublishedWithRetry(const char* logPrefix, const char* method, void* target, void* wrapperFn,
                                        TrampolinePublisher publisher, void* publisherContext,
                                        int minimumExternalPatchSize, unsigned integerArgumentCount = 4);

// True only for an entry jump that differs from the image on disk. Never treats a module-owned thunk as a patch.
bool HasForeignEntryHook(void* target);

// Forget bookkeeping only after the owner observed this image unload. Never reads or writes the old address;
// published trampolines remain resident. Call outside loader notification, before hooking a reloaded address.
void ForgetUnloadedDeepHook(void* target);
// The same for an entry hook (Install*/InstallPublishedBatch): a fresh image mapped at the old address carries none
// of CE's patches, and the retained record would refuse hooking it.
void ForgetUnloadedHook(void* target);
// The loader unloaded this image. Every later install at an address inside it drops the old image's record itself, so
// a reloaded DLL is hooked like a new one. Loader-safe: one leaf lock, no loader call, no logging.
void NoteImageUnloaded(const void* base, size_t size);

// Remove a deep hook installed by InstallDeepHook.
bool RemoveDeepHook(void* target);

// Create a bypass trampoline for a function whose entry point has been patched
// with an E9/FF25 JMP by an external hook (e.g. Streamline).
//
// Reads original (unhooked) bytes from the DLL on disk and builds a trampoline
// that executes the original prologue, then jumps past the verified live patch
// span to resume normal execution. Does NOT modify the target function.
//
// Use case: calling the returned pointer invokes the real function body while
// completely skipping the external E9/FF25 JMP hook at the entry point, including
// any patched filler bytes after that jump.
//
// Returns callable trampoline pointer, or nullptr on failure.
void* CreateBypassTrampoline(void* target);

// The foreign entry an install chained to (ForeignEntryPolicy::kPrepend over another component's
// entry jump), so callers can re-decide that forward later. False for an ordinary install or when CE
// left the entry to its owner.
bool GetChainedForward(void* target, void** chainedEntryOut);

// The loader reported a module unload, so any chained foreign entry may have left with it. Cheap and
// loader-safe (one relaxed atomic increment); callers holding a chain re-check it once per epoch.
void NoteChainedForwardModuleUnload();

// Bumped by every NoteChainedForwardModuleUnload, so a caller can cache a chain verdict per epoch
// instead of re-querying memory on every call.
uint64_t ChainedForwardEpoch();

// Whether a chained foreign entry may still be called right now: its bytes are committed executable
// memory AND CE's prepended entry patch is still the live one. kOwnerGone once the owning component
// has unloaded or restored the module's own entry bytes. Read-only, no loader call, takes the hook
// lock - so cache the verdict per ChainedForwardEpoch instead of asking on every call.
ce::inline_hook_policy::ChainedForwardState ChainedForwardStatus(void* target, const void* chainedEntry);

// Report whether CE's installed entry patch at `target` is still the live one.
// Returns false when CE never hooked the target, or when another component has
// re-patched those bytes over CE (the foreign tools that share dxgi!Present all
// restore/re-install those same bytes, and whichever re-hooks while CE's patch
// is live records CE as its own chain successor). `currentJumpTargetOut`
// receives the live entry jump's target when the replacement is a chainable
// E9/FF25 jump, so callers can attribute the new owner. Read-only.
bool IsInstalledEntryPatchIntact(void* target, void** currentJumpTargetOut);

// Check if an address falls within any sealed trampoline pool.
bool IsInTrampolinePool(void* address);

// Returns pool base/protection for diagnostics when address is inside a pool.
bool GetTrampolinePoolInfo(void* address, void** poolBaseOut, DWORD* protectOut);

// Code CE generates that is not a hook trampoline (call-forwarding thunks). The page starts
// writable and not executable; SealCodePage makes it execute/read and, under Control Flow
// Guard, registers exactly `entryCount` entrypoints spaced `entryStride` bytes (a multiple
// of 16) from the page start as valid call targets. A page that fails to seal is released.
// Sealed pages are never freed.
uint8_t* AllocateWritableCodePage(size_t size);
bool SealCodePage(void* page, size_t size, size_t entryStride, size_t entryCount);

}  // namespace InlineHook
