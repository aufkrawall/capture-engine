#pragma once

#include <cstddef>
#include <vector>

#include "hook/hooking/inline_hook.h"

// The inline-hook engine driven directly, for targets a flow test owns (its own functions, a fake runtime it loads
// and unloads). Exists only in the isolated flow DLL.

namespace {
void PublishFlowProbeTrampoline(void* trampoline, void* context) {
    *static_cast<void**>(context) = trampoline;
}
}  // namespace

extern "C" __declspec(dllexport) void* CEFlow_InstallDeepHook(void* target, void* wrapper,
                                                               unsigned integerArgumentCount) {
    void* trampoline = nullptr;
    InlineHook::InstallDeepHookPublished(target, wrapper, PublishFlowProbeTrampoline, &trampoline, 0,
                                         ce::hook_patch::UnstableSnapshotPolicy::kRefuse, integerArgumentCount);
    return trampoline;
}

extern "C" __declspec(dllexport) bool CEFlow_RemoveDeepHook(void* target) {
    return InlineHook::RemoveDeepHook(target);
}

namespace {
struct FlowBatchPublication {
    void** trampoline = nullptr;
    unsigned char* changeWhenPublished = nullptr;
};
void PublishFlowBatchTrampoline(void* trampoline, void* context) {
    const auto& publication = *static_cast<const FlowBatchPublication*>(context);
    *publication.trampoline = trampoline;
    if (trampoline && publication.changeWhenPublished) {
        publication.changeWhenPublished[1] ^= 0x40;
    }
}
}  // namespace

// Hooks `count` functions in one batch. `changedTarget`, if any, is one of them: its code changes after the batch has
// prepared it, so the batch cannot commit it.
extern "C" __declspec(dllexport) size_t CEFlow_InstallInlineHookBatch(void* const* targets, void* const* detours,
                                                                      void** trampolines, bool* installed,
                                                                      size_t count, void* changedTarget) {
    std::vector<InlineHook::PublishedHookSpec> hooks(count);
    std::vector<FlowBatchPublication> publications(count);
    std::vector<void*> returned(count);
    for (size_t i = 0; i < count; ++i) {
        trampolines[i] = nullptr;
        publications[i].trampoline = &trampolines[i];
        if (targets[i] == changedTarget) {
            publications[i].changeWhenPublished = static_cast<unsigned char*>(changedTarget);
        }
        hooks[i].target = targets[i];
        hooks[i].detour = detours[i];
        hooks[i].outTrampoline = &returned[i];
        hooks[i].publisher = PublishFlowBatchTrampoline;
        hooks[i].publisherContext = &publications[i];
    }
    const size_t result = InlineHook::InstallPublishedBatch(hooks.data(), count);
    for (size_t i = 0; i < count; ++i) {
        installed[i] = hooks[i].installed;
    }
    return result;
}

extern "C" __declspec(dllexport) void CEFlow_NoteImageUnloaded(const void* base, size_t size) {
    InlineHook::NoteImageUnloaded(base, size);
}

extern "C" __declspec(dllexport) bool CEFlow_RemoveInlineHook(void* target) {
    return InlineHook::Remove(target);
}
