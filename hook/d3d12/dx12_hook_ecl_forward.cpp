#include "dx12_hook_ecl_forward.h"

#include "hook/metrics/hook_cpu_cost.h"
#include "hook/sharpen/gamma_external_submission.h"

namespace ce::dx12_ecl_forward {
namespace {

dx12_overlay_policy::EclBreakTargetClass ClassifyBreakTarget(ExecuteCommandListsPtr candidate) {
    const ExecuteCommandListsPtr native = ce::dx12_queue_dispatch::NativeMethodForCallable(candidate);
    char modulePath[MAX_PATH] = {};
    const bool resolved =
        TryGetModulePathFromCodeAddress(reinterpret_cast<const void*>(native), modulePath, sizeof(modulePath));
    return dx12_overlay_policy::ClassifyEclBreakTargetCandidate(resolved, modulePath);
}

}  // namespace

thread_local int recursionDepth = 0;

// Chooses the deepest provably safe ExecuteCommandLists for a recursion break.
// Never returns a known third-party overlay proxy hook (ReShade throws
// resource_deadlock_would_occur when re-entered with the wrapped real queue) or
// CE's own detour.
ExecuteCommandListsPtr ResolveRecursionBreakTarget(ID3D12CommandQueue* queue) {
    void** queueVtable = queue ? *reinterpret_cast<void***>(queue) : nullptr;
    char queueVtablePath[MAX_PATH] = {};
    const bool queueVtableResolved = TryGetModulePathFromCodeAddress(
        reinterpret_cast<const void*>(queueVtable), queueVtablePath, sizeof(queueVtablePath));

    const ExecuteCommandListsPtr perQueueOriginal = GetOriginalExecuteCommandLists(queue);
    // Only a resolved ECL of the queue's own implementation is a candidate (a debug-layer or capture-tool
    // queue lives in another image even where its module classifies like D3D12's).
    const ExecuteCommandListsPtr realD3D12Ecl = DX12_RealD3D12ECLForQueue(queue, "ECL recursion break");
    switch (dx12_overlay_policy::SelectEclRecursionBreakTarget(
        dx12_overlay_policy::ClassifyEclBreakTargetCandidate(queueVtableResolved, queueVtablePath),
        ClassifyBreakTarget(perQueueOriginal), ClassifyBreakTarget(realD3D12Ecl))) {
        case dx12_overlay_policy::EclBreakSelection::kPerQueueOriginal:
            return perQueueOriginal;
        case dx12_overlay_policy::EclBreakSelection::kRealD3D12Ecl:
            return realD3D12Ecl;
        case dx12_overlay_policy::EclBreakSelection::kNone:
            return nullptr;
    }
    return nullptr;
}

void TransparentNativeFSRCallback(ID3D12CommandQueue* queue, UINT numCommandLists,
                                  ID3D12CommandList* const* commandLists) {
    if (recursionDepth >= 2) {
        static std::atomic<int> s_loopBackLogCount{0};
        const int logCount = s_loopBackLogCount.fetch_add(1, std::memory_order_relaxed);
        if (logCount < 5 || (logCount % 1000) == 0) {
            HookLogImportant(
                "DX12: Native-FSR transparent ECL recursion target looped back - dropping submission "
                "(queue=%p lists=%u depth=%d log=%d)",
                queue, numCommandLists, recursionDepth, logCount + 1);
        }
        return;
    }

    ExecuteCommandListsPtr target =
        recursionDepth == 0 ? GetOriginalExecuteCommandLists(queue) : ResolveRecursionBreakTarget(queue);
    if (!target && recursionDepth == 0)
        target = DX12_RealD3D12ECLForQueue(queue, "native-FSR transparent forward");

    if (!target) {
        static std::atomic<int> s_unresolvedLogCount{0};
        const int logCount = s_unresolvedLogCount.fetch_add(1, std::memory_order_relaxed);
        if (logCount < 5 || (logCount % 1000) == 0) {
            HookLogImportant(
                "DX12: Native-FSR transparent ECL forward has no safe target - dropping submission "
                "(queue=%p lists=%u depth=%d log=%d)",
                queue, numCommandLists, recursionDepth, logCount + 1);
        }
        return;
    }

    ++recursionDepth;
    auto depthGuard = make_scope_guard([&]() { --recursionDepth; });
    ScopedHookForwardedCall forwardedCycles;
    target(queue, numCommandLists, commandLists);
    ce::sharpen::NotifyRuntimePostProcessSubmitted(queue, numCommandLists, commandLists);
}

bool IsPresentedFrameForCapture(int eclSubmissionCount, const present_association::PresentFrameVerdict& verdict) {
    const auto runtimeMode = g_FGCompat.GetRuntimeMode();
    const bool runtimeModeGenerates =
        runtimeMode != fg_runtime::RuntimeMode::kOff && runtimeMode != fg_runtime::RuntimeMode::kStreamlineNoFG;
    const bool frameGenerationMayPresent = dx12_overlay_policy::MayFrameGenerationProduceThisPresent(
        runtimeModeGenerates, DXGIShared::g_StreamlineFGRunning.load(std::memory_order_acquire),
        dx12_hook_g_NativeFSRInternalNoCallbackComposition.load(std::memory_order_acquire));
    const bool capture = dx12_overlay_policy::IsPresentedFrameForCapture(eclSubmissionCount == 0, verdict.known,
                                                                         frameGenerationMayPresent);
    if (eclSubmissionCount == 0 && !verdict.known && !frameGenerationMayPresent) {
        // Steady state in the FG-off phase after FSR FG (the game's submissions
        // land on a queue frame classification does not count): one line per
        // 3000 such Presents shows the phase without a line per frame.
        static std::atomic<uint64_t> s_uncountedApplicationPresents{0};
        const uint64_t uncounted = s_uncountedApplicationPresents.fetch_add(1, std::memory_order_relaxed) + 1;
        if (uncounted <= 5 || (uncounted % 3000) == 0) {
            HookLogImportant(
                "DX12: Present without counted command lists is capturable as an application frame - no "
                "frame-generation runtime can present here (runtime=%s classificationQueue=%p count=%llu tid=0x%04lX)",
                fg_runtime::GetRuntimeModeName(runtimeMode), GetFrameClassificationQueue(),
                static_cast<unsigned long long>(uncounted), GetCurrentThreadId());
        }
    }
    if (verdict.known) {
        // A recording of a 2x runtime should show about as many generated as
        // application outputs here; a generated count stuck at zero means the
        // runtime stopped reporting generated frames to the callback.
        static std::atomic<uint64_t> s_generatedOutputs{0};
        static std::atomic<uint64_t> s_applicationOutputs{0};
        const uint64_t generated =
            verdict.generated ? s_generatedOutputs.fetch_add(1, std::memory_order_relaxed) + 1
                              : s_generatedOutputs.load(std::memory_order_relaxed);
        const uint64_t application =
            verdict.generated ? s_applicationOutputs.load(std::memory_order_relaxed)
                              : s_applicationOutputs.fetch_add(1, std::memory_order_relaxed) + 1;
        const uint64_t outputs = generated + application;
        if (outputs <= 5 || (outputs % 3000) == 0) {
            HookLogImportant(
                "DX12: Present callback verdict makes this runtime output capturable "
                "(callback=%s eclLists=%d bridgeExpected=%d generatedOutputs=%llu applicationOutputs=%llu "
                "tid=0x%04lX)",
                verdict.generated ? "generated" : "application", eclSubmissionCount,
                dx12_hook_g_FFXPresentCallbackBridgeExpected.load(std::memory_order_acquire) ? 1 : 0,
                static_cast<unsigned long long>(generated), static_cast<unsigned long long>(application),
                GetCurrentThreadId());
        }
    }
    return capture;
}

}  // namespace ce::dx12_ecl_forward
