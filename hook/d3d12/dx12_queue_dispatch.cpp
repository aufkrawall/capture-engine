#include "dx12_queue_dispatch.h"

#include "dx12_overlay_policy/queue_dispatch_policy.h"
#include "execute_dispatch_registry.h"
#include "dx12_hook_internal.h"
#include "hook/hooking/inline_hook.h"
#include "common/logging/log_meter.h"

#include <algorithm>
#include <map>
#include <mutex>
#include <vector>

namespace ce::dx12_queue_dispatch {
namespace {
// NOLINTNEXTLINE(bugprone-throwing-static-initialization) - process-lifetime synchronization must initialize before hooks are callable.
ce::dx12::ExecuteDispatchRegistry<ExecuteCommandListsPtr> registry;
// NOLINTNEXTLINE(bugprone-throwing-static-initialization) - process-lifetime synchronization must initialize before hooks are callable.
ce::dx12::ExecuteDispatchRegistry<SignalPtr> signalRegistry;

// One line per chained-forward state change, not per call: the transition is what a session has to
// show, because the next submit after it either reached the component's code or CE's own.
template <typename Target>
void LogChainedForwardTransition(Target nativeMethod, Target chainedEntry, Target chainFreeOriginal,
                                 ce::inline_hook_policy::ChainedForwardState previous,
                                 ce::inline_hook_policy::ChainedForwardState current) {
    static ce::log_meter::ChangeGate gate;
    const auto verdict = gate.Observe(ce::log_meter::FieldKey(nativeMethod, current));
    if (!verdict)
        return;
    const bool usesOwnContinuation = current == ce::inline_hook_policy::ChainedForwardState::kOwnerGone &&
                                     chainFreeOriginal != nullptr;
    HookLogImportant(
        "DX12 ECL: chained third-party forward %s -> %s (method=%p chainedEntry=%p ceContinuation=%p); "
        "submissions now call %s%s",
        ce::inline_hook_policy::ChainedForwardStateName(previous),
        ce::inline_hook_policy::ChainedForwardStateName(current), reinterpret_cast<void*>(nativeMethod),
        reinterpret_cast<const void*>(chainedEntry), reinterpret_cast<void*>(chainFreeOriginal),
        usesOwnContinuation ? "CE's own continuation" : "the chained entry",
        ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
}

template <typename Target>
class InlineMethodTable {
public:
    void Record(void** vtable, Target nativeMethod, Target trampoline) {
        if (!vtable || !nativeMethod || !trampoline)
            return;
        std::lock_guard<std::mutex> lock(mutex_);
        vtableNative_[vtable] = nativeMethod;
        for (auto& pair : pairs_) {
            if (pair.nativeMethod == nativeMethod) {
                pair.trampoline = trampoline;
                return;
            }
        }
        pairs_.push_back({nativeMethod, trampoline});
    }

    bool TryGetBoundNative(void** vtable, Target* outNative) const {
        if (!vtable)
            return false;
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = vtableNative_.find(vtable);
        if (it == vtableNative_.end())
            return false;
        if (outNative)
            *outNative = it->second;
        return true;
    }

    Target TrampolineForNative(Target nativeMethod) const {
        if (!nativeMethod)
            return nullptr;
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& pair : pairs_) {
            if (pair.nativeMethod == nativeMethod)
                return pair.trampoline;
        }
        return nullptr;
    }

    Target NativeForCallable(Target callable) const {
        if (!callable)
            return nullptr;
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& pair : pairs_) {
            if (pair.trampoline == callable || pair.chainFreeOriginal == callable)
                return pair.nativeMethod;
        }
        return callable;
    }

    // True once this method's chain is recorded, so the bypass trampoline is built once per method
    // rather than on every capture pass (CreateBypassTrampoline re-reads the image before caching).
    bool HasChainedForward(Target nativeMethod) const {
        if (!nativeMethod)
            return false;
        std::lock_guard<std::mutex> lock(mutex_);
        return std::any_of(pairs_.begin(), pairs_.end(), [nativeMethod](const Pair& pair) {
            return pair.nativeMethod == nativeMethod && pair.chainedEntry != nullptr;
        });
    }

    // The install had to prepend over another component's entry jump, so the published trampoline
    // forwards into that component's code. `chainFreeOriginal` is CE's own continuation over the
    // pristine image bytes: the pointer to call once those bytes are gone (inline_hook_policy.h).
    void RecordChainedForward(Target nativeMethod, Target chainedEntry, Target chainFreeOriginal) {
        if (!nativeMethod || !chainedEntry)
            return;
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto& pair : pairs_) {
            if (pair.nativeMethod == nativeMethod) {
                pair.chainedEntry = chainedEntry;
                pair.chainFreeOriginal = chainFreeOriginal;
                pair.chainEpoch = 0;
                pair.chainState = ce::inline_hook_policy::ChainedForwardState::kNone;
                return;
            }
        }
    }

    // TrampolineForNative() once the chained forward has been re-decided: a chain whose owner left
    // the process resolves to CE's own continuation instead of a jump into freed memory. Cached per
    // loader epoch, so the memory query runs once per module unload rather than once per call.
    Target LiveTrampolineForNative(Target nativeMethod) {
        if (!nativeMethod)
            return nullptr;
        Target chained = nullptr;
        Target chainFree = nullptr;
        uint64_t chainEpoch = 0;
        ce::inline_hook_policy::ChainedForwardState chainState = ce::inline_hook_policy::ChainedForwardState::kNone;
        Target trampoline = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto it = std::find_if(pairs_.begin(), pairs_.end(),
                                         [nativeMethod](const Pair& pair) { return pair.nativeMethod == nativeMethod; });
            if (it == pairs_.end())
                return nullptr;
            trampoline = it->trampoline;
            chained = it->chainedEntry;
            chainFree = it->chainFreeOriginal;
            chainEpoch = it->chainEpoch;
            chainState = it->chainState;
        }
        if (!chained)
            return trampoline;
        const uint64_t epoch = InlineHook::ChainedForwardEpoch();
        if (epoch != chainEpoch) {
            // Outside the table lock: the hook engine has its own lock and must never be nested here.
            const ce::inline_hook_policy::ChainedForwardState previous = chainState;
            chainState = InlineHook::ChainedForwardStatus(reinterpret_cast<void*>(nativeMethod),
                                                           reinterpret_cast<const void*>(chained));
            {
                std::lock_guard<std::mutex> lock(mutex_);
                for (auto& pair : pairs_) {
                    if (pair.nativeMethod == nativeMethod) {
                        pair.chainEpoch = epoch;
                        pair.chainState = chainState;
                        break;
                    }
                }
            }
            if (chainState != previous) {
                LogChainedForwardTransition(nativeMethod, chained, chainFree, previous, chainState);
            }
        }
        return ce::inline_hook_policy::ChooseChainedForward(chainState, chainFree != nullptr) ==
                       ce::inline_hook_policy::ChainedForwardChoice::kChainFreeOriginal
                   ? chainFree
                   : trampoline;
    }

    void ClearVTableBindings() {
        std::lock_guard<std::mutex> lock(mutex_);
        // Keep pairs_ for process lifetime: installed inline hooks remain live in
        // D3D12Core.dll, so Resolve() and CallableMethodForNative() must still
        // recover their exact trampolines after Reset().
        vtableNative_.clear();
    }

private:
    struct Pair {
        Target nativeMethod = nullptr;
        Target trampoline = nullptr;
        // Set only when the install prepended over another component's entry jump.
        Target chainedEntry = nullptr;
        Target chainFreeOriginal = nullptr;
        uint64_t chainEpoch = 0;
        ce::inline_hook_policy::ChainedForwardState chainState = ce::inline_hook_policy::ChainedForwardState::kNone;
    };
    mutable std::mutex mutex_;
    std::vector<Pair> pairs_;
    std::map<void**, Target> vtableNative_;
};

// NOLINTNEXTLINE(bugprone-throwing-static-initialization) - process-lifetime synchronization must initialize before hooks are callable.
InlineMethodTable<ExecuteCommandListsPtr> inlineEclTable;
// NOLINTNEXTLINE(bugprone-throwing-static-initialization) - process-lifetime synchronization must initialize before hooks are callable.
InlineMethodTable<SignalPtr> inlineSignalTable;

ExecuteCommandListsPtr ReadSlot(void** vtable) {
    return reinterpret_cast<ExecuteCommandListsPtr>(std::atomic_ref<void*>(vtable[10]).load(std::memory_order_acquire));
}

SignalPtr ReadSignalSlot(void** vtable) {
    return reinterpret_cast<SignalPtr>(std::atomic_ref<void*>(vtable[14]).load(std::memory_order_acquire));
}

bool ShouldUseInlineHook(void** vtable, const void* methodAddress) {
    char vtablePath[MAX_PATH] = {};
    char methodPath[MAX_PATH] = {};
    const bool vtableResolved =
        TryGetModulePathFromCodeAddress(reinterpret_cast<const void*>(vtable), vtablePath, sizeof(vtablePath));
    const bool methodResolved = TryGetModulePathFromCodeAddress(methodAddress, methodPath, sizeof(methodPath));
    return ce::dx12_overlay_policy::ShouldInlineHookCommandQueueMethod(vtableResolved, vtablePath, methodResolved,
                                                                       methodPath);
}

template <typename Target>
void PublishTrampolineToOriginal(void* trampoline, void* context) {
    auto* targetSlot = static_cast<Target*>(context);
    if (!targetSlot)
        return;
    std::atomic_ref<Target>(*targetSlot).store(reinterpret_cast<Target>(trampoline), std::memory_order_release);
}

template <typename Target>
bool TryInstallInlineQueueHook(void** vtable, Target current, Target detour, Target* original,
                               InlineMethodTable<Target>& inlineTable, const char* methodName, size_t slotIndex) {
    void* trampoline = nullptr;
    if (InlineHook::TryGetInstalledTrampoline(reinterpret_cast<void*>(current), reinterpret_cast<void*>(detour),
                                              &trampoline) &&
        trampoline) {
        *original = reinterpret_cast<Target>(trampoline);
        inlineTable.Record(vtable, current, *original);
        return true;
    }
    if (InlineHook::InstallPublished(reinterpret_cast<void*>(current), reinterpret_cast<void*>(detour), &trampoline,
                                     &PublishTrampolineToOriginal<Target>, static_cast<void*>(original)) &&
        trampoline) {
        *original = reinterpret_cast<Target>(trampoline);
        inlineTable.Record(vtable, current, *original);
        static ce::log_meter::StreamChangeGate<8> s_inlineLogGate;
        if (const auto verdict = s_inlineLogGate.Observe(ce::log_meter::FieldKey(methodName, current),
                                                         ce::log_meter::FieldKey(trampoline, vtable))) {
            HookLogImportant(
                "DX12 %s: inline-hooked native D3D12 method at %p (trampoline=%p, vtable=%p) - vtable[%zu] preserved "
                "untouched%s",
                methodName, reinterpret_cast<void*>(current), trampoline, static_cast<void*>(vtable), slotIndex,
                ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
        }
        return true;
    }
    static ce::log_meter::StreamChangeGate<4> s_inlineFallbackGate;
    if (const auto verdict = s_inlineFallbackGate.Observe(ce::log_meter::FieldKey(methodName, current),
                                                          ce::log_meter::FieldKey(vtable))) {
        HookLogImportant(
            "DX12 %s: inline hook on native D3D12 method %p unavailable (vtable=%p) - falling back to vtable[%zu] "
            "hook%s",
            methodName, reinterpret_cast<void*>(current), static_cast<void*>(vtable), slotIndex,
            ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
    }
    return false;
}
}  // namespace

namespace {

// A prepend over another component's entry jump publishes a trampoline that forwards into that
// component's code. Remember the foreign entry and CE's own continuation, so every later caller can
// fall back once those bytes are gone (inline_hook_policy.h).
void RecordChainedForwardFor(ExecuteCommandListsPtr nativeMethod) {
    if (!nativeMethod || inlineEclTable.HasChainedForward(nativeMethod))
        return;
    void* chainedEntry = nullptr;
    if (!InlineHook::GetChainedForward(reinterpret_cast<void*>(nativeMethod), &chainedEntry))
        return;
    // Forked off here rather than in the caller: the bypass trampoline replays the module's own
    // prolog bytes, so it reaches the implementation without that component in between. Built once,
    // while the component is still loaded and its entry patch is the live one.
    ExecuteCommandListsPtr chainFree = reinterpret_cast<ExecuteCommandListsPtr>(
        InlineHook::CreateBypassTrampoline(reinterpret_cast<void*>(nativeMethod)));
    static ce::log_meter::ChangeGate chainedGate;
    if (const auto verdict = chainedGate.Observe(ce::log_meter::FieldKey(chainedEntry, chainFree))) {
        HookLogImportant(
            "DX12 ECL: chained third-party entry %p owns native method %p; CE keeps continuation %p for "
            "when that component's code leaves the process%s",
            chainedEntry, reinterpret_cast<void*>(nativeMethod), reinterpret_cast<void*>(chainFree),
            ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
    }
    inlineEclTable.RecordChainedForward(nativeMethod, reinterpret_cast<ExecuteCommandListsPtr>(chainedEntry),
                                        chainFree);
}

// Resolve() answers with whatever CE published for the method, which for a chained install forwards
// into another component's code. Re-decide that per loader epoch so a component that unloaded cannot
// leave CE jumping into freed memory.
ExecuteCommandListsPtr LiveCallable(ExecuteCommandListsPtr callable) {
    if (!callable)
        return callable;
    const ExecuteCommandListsPtr nativeMethod = inlineEclTable.NativeForCallable(callable);
    if (!nativeMethod || nativeMethod == callable)
        return callable;
    const ExecuteCommandListsPtr live = inlineEclTable.LiveTrampolineForNative(nativeMethod);
    return live ? live : callable;
}

}  // namespace

Capture CaptureVTable(void** vtable) {
    if (!vtable)
        return {CaptureResult::kFailed};
    const ExecuteCommandListsPtr current = ReadSlot(vtable);
    ExecuteCommandListsPtr boundNative = nullptr;
    if (registry.HasBinding(vtable) && inlineEclTable.TryGetBoundNative(vtable, &boundNative)) {
        if (current == boundNative)
            return {CaptureResult::kKnown, boundNative};
        return {CaptureResult::kFollower, boundNative};
    }

    const bool preferInline = ShouldUseInlineHook(vtable, reinterpret_cast<const void*>(current));
    const auto result =
        registry.Install(vtable, current, &DetourExecuteCommandLists, [&](ExecuteCommandListsPtr* original) {
            if (preferInline && TryInstallInlineQueueHook(vtable, current, &DetourExecuteCommandLists, original,
                                                          inlineEclTable, "ECL", 10)) {
                return true;
            }
            return VTableHook::Create(static_cast<void*>(&vtable[10]), reinterpret_cast<void*>(&DetourExecuteCommandLists),
                                      reinterpret_cast<void**>(original)) == VTableHook::Success;
        });
    using Result = decltype(registry)::InstallResult;
    const ExecuteCommandListsPtr reportedOriginal = inlineEclTable.NativeForCallable(result.original);
    if (result.result == Result::kCaptured || result.result == Result::kKnown) {
        // Only a fresh or confirmed CE-owned install can carry a chained forward; kFollower means
        // another component's binding, and kRetired a torn-down one.
        RecordChainedForwardFor(reportedOriginal);
    }
    switch (result.result) {
        case Result::kCaptured:
            return {CaptureResult::kCaptured, reportedOriginal};
        case Result::kKnown:
            return {CaptureResult::kKnown, reportedOriginal};
        case Result::kFollower:
            return {CaptureResult::kFollower, reportedOriginal};
        case Result::kRetired:
            return {CaptureResult::kRetired, reportedOriginal};
        case Result::kFailed:
            return {CaptureResult::kFailed};
    }
    return {CaptureResult::kFailed};
}

ExecuteCommandListsPtr Resolve(ID3D12CommandQueue* queue) {
    void** vtable = queue ? *reinterpret_cast<void***>(queue) : nullptr;
    if (!vtable)
        return nullptr;
    auto target = registry.ResolveInterception(
        vtable, &DetourExecuteCommandLists,
        [&] {
            void* original = nullptr;
            VTableHook::GetOriginal(static_cast<void*>(&vtable[10]), reinterpret_cast<void*>(&DetourExecuteCommandLists),
                                    &original);
            if (original)
                return reinterpret_cast<ExecuteCommandListsPtr>(original);
            const ExecuteCommandListsPtr live = ReadSlot(vtable);
            if (const ExecuteCommandListsPtr tramp = inlineEclTable.TrampolineForNative(live))
                return tramp;
            void* installedTramp = nullptr;
            if (live && InlineHook::TryGetInstalledTrampoline(reinterpret_cast<void*>(live),
                                                              reinterpret_cast<void*>(&DetourExecuteCommandLists),
                                                              &installedTramp)) {
                return reinterpret_cast<ExecuteCommandListsPtr>(installedTramp);
            }
            return static_cast<ExecuteCommandListsPtr>(nullptr);
        },
        [&] { return ReadSlot(vtable); });
    if (!target) {
        static ce::log_meter::ChangeGate missing;
        const auto verdict = missing.Observe(ce::log_meter::FieldKey(vtable));
        if (verdict) {
            HookLogImportant("DX12 ECL: no exact predecessor for intercepted queue=%p vtable=%p%s", queue, vtable,
                             ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
        }
    }
    return LiveCallable(target);
}

SignalCapture CaptureSignalVTable(void** vtable) {
    if (!vtable)
        return {CaptureResult::kFailed};
    const SignalPtr current = ReadSignalSlot(vtable);
    SignalPtr boundNative = nullptr;
    if (signalRegistry.HasBinding(vtable) && inlineSignalTable.TryGetBoundNative(vtable, &boundNative)) {
        if (current == boundNative)
            return {CaptureResult::kKnown, boundNative};
        return {CaptureResult::kFollower, boundNative};
    }

    const bool preferInline = ShouldUseInlineHook(vtable, reinterpret_cast<const void*>(current));
    const auto result =
        signalRegistry.Install(vtable, current, &DetourTraceCommandQueueSignal, [&](SignalPtr* original) {
            if (preferInline && TryInstallInlineQueueHook(vtable, current, &DetourTraceCommandQueueSignal, original,
                                                          inlineSignalTable, "Signal", 14)) {
                return true;
            }
            return VTableHook::Create(static_cast<void*>(&vtable[14]),
                                      reinterpret_cast<void*>(&DetourTraceCommandQueueSignal),
                                      reinterpret_cast<void**>(original)) == VTableHook::Success;
        });
    using Result = decltype(signalRegistry)::InstallResult;
    const SignalPtr reportedOriginal = inlineSignalTable.NativeForCallable(result.original);
    switch (result.result) {
        case Result::kCaptured:
            return {CaptureResult::kCaptured, reportedOriginal};
        case Result::kKnown:
            return {CaptureResult::kKnown, reportedOriginal};
        case Result::kFollower:
            return {CaptureResult::kFollower, reportedOriginal};
        case Result::kRetired:
            return {CaptureResult::kRetired, reportedOriginal};
        case Result::kFailed:
            return {CaptureResult::kFailed};
    }
    return {CaptureResult::kFailed};
}

SignalPtr ResolveSignal(ID3D12CommandQueue* queue) {
    void** vtable = queue ? *reinterpret_cast<void***>(queue) : nullptr;
    SignalPtr target = nullptr;
    if (vtable) {
        target = signalRegistry.ResolveInterception(
            vtable, &DetourTraceCommandQueueSignal,
            [&] {
                void* original = nullptr;
                VTableHook::GetOriginal(static_cast<void*>(&vtable[14]),
                                        reinterpret_cast<void*>(&DetourTraceCommandQueueSignal), &original);
                if (original)
                    return reinterpret_cast<SignalPtr>(original);
                const SignalPtr live = ReadSignalSlot(vtable);
                if (const SignalPtr tramp = inlineSignalTable.TrampolineForNative(live))
                    return tramp;
                void* installedTramp = nullptr;
                if (live && InlineHook::TryGetInstalledTrampoline(reinterpret_cast<void*>(live),
                                                                  reinterpret_cast<void*>(&DetourTraceCommandQueueSignal),
                                                                  &installedTramp)) {
                    return reinterpret_cast<SignalPtr>(installedTramp);
                }
                return static_cast<SignalPtr>(nullptr);
            },
            [&] { return ReadSignalSlot(vtable); });
    }
    if (!target) {
        static ce::log_meter::ChangeGate missing;
        const auto verdict = missing.Observe(ce::log_meter::FieldKey(queue, vtable));
        if (verdict) {
            HookLogImportant("DX12 Signal: no exact predecessor for queue=%p vtable=%p%s", queue, vtable,
                             ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
        }
    }
    return target;
}

ExecuteCommandListsPtr CallableMethodForNative(ExecuteCommandListsPtr nativeMethod) {
    if (!nativeMethod)
        return nullptr;
    if (const ExecuteCommandListsPtr tramp = inlineEclTable.LiveTrampolineForNative(nativeMethod))
        return tramp;
    return nativeMethod;
}

SignalPtr CallableSignalForNative(SignalPtr nativeMethod) {
    if (!nativeMethod)
        return nullptr;
    if (const SignalPtr tramp = inlineSignalTable.TrampolineForNative(nativeMethod))
        return tramp;
    return nativeMethod;
}

ExecuteCommandListsPtr NativeMethodForCallable(ExecuteCommandListsPtr callable) {
    return inlineEclTable.NativeForCallable(callable);
}

bool MethodsShareImplementation(ExecuteCommandListsPtr a, ExecuteCommandListsPtr b) {
    if (!a || !b)
        return false;
    return a == b || NativeMethodForCallable(a) == NativeMethodForCallable(b);
}

const void* InlineEclEntryOwnedByDetour(const void* liveEntry) {
    if (!liveEntry)
        return nullptr;
    // TryGetInstalledTrampoline matches CE's own record for this exact detour and re-reads the entry bytes, so a
    // foreign patch written over CE's afterwards (that overlay now sits above CE) is never reported as CE's.
    void* trampoline = nullptr;
    if (!InlineHook::TryGetInstalledTrampoline(const_cast<void*>(liveEntry),
                                               reinterpret_cast<void*>(&DetourExecuteCommandLists), &trampoline) ||
        !trampoline) {
        return nullptr;
    }
    return liveEntry;
}

bool HasBinding(ID3D12CommandQueue* queue) {
    return queue && registry.HasBinding(*reinterpret_cast<void***>(queue));
}

std::vector<Binding> Snapshot() {
    std::vector<Binding> result;
    for (const auto& entry : registry.Snapshot())
        result.push_back({entry.vtable, inlineEclTable.NativeForCallable(entry.original)});
    return result;
}
uint64_t Generation() {
    return registry.Generation();
}
void Reset() {
    registry.Reset();
    signalRegistry.Reset();
    inlineEclTable.ClearVTableBindings();
    inlineSignalTable.ClearVTableBindings();
}

}  // namespace ce::dx12_queue_dispatch
