#include "dx12_ffx_suspend_overlay_internal.h"

namespace ce::dx12_ffx_suspend_overlay {
namespace {
using detail::RendererState;
using detail::ResolveRtvFormat;
using detail::ComPtr;

// NOLINTNEXTLINE(bugprone-throwing-static-initialization) - std::mutex-family constructors are noexcept on this toolchain
std::recursive_mutex g_StateMutex;
std::unordered_map<void*, std::unique_ptr<RendererState>> g_ProxyStates;
// The UI-resource baseline and final-batch renderer intentionally coexist during bootstrap. Keeping separate
// maps prevents a still-needed baseline render from retiring the inline-marker state before its first marker
// can prove completion on the next proxy Present.
std::unordered_map<void*, std::unique_ptr<RendererState>> g_InlineProxyStates;
// Lists the present callback's own adapter draws into when its overlay waits for the Present.
std::unique_ptr<RendererState> g_CallbackOutputState;
std::vector<std::unique_ptr<RendererState>> g_RetiredStates;
std::atomic<bool> g_ShuttingDown{false};

void PruneRetiredStates() {
    auto it = g_RetiredStates.begin();
    while (it != g_RetiredStates.end()) {
        if ((*it)->IsGpuComplete()) {
            it = g_RetiredStates.erase(it);
        } else {
            ++it;
        }
    }
}

void RetireState(std::unique_ptr<RendererState>& state, const char* reason) {
    if (!state) {
        return;
    }
    state->ReleaseProxyLifetime();
    if (state->IsGpuComplete()) {
        state.reset();
        return;
    }
    HookLogImportant("DX12: Retaining in-flight FSR-suspend overlay resources across %s",
                     reason ? reason : "renderer change");
    g_RetiredStates.emplace_back(std::move(state));
}

bool IsDrawableTarget(const D3D12_RESOURCE_DESC& desc) {
    return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc.Width != 0 && desc.Height != 0 &&
           desc.SampleDesc.Count == 1 && (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) != 0;
}

// The renderer that prepared an output, also after it was retired. Under g_StateMutex.
RendererState* FindRenderer(const void* renderer) {
    if (!renderer) {
        return nullptr;
    }
    if (g_CallbackOutputState.get() == renderer) {
        return g_CallbackOutputState.get();
    }
    const auto found = std::find_if(g_InlineProxyStates.begin(), g_InlineProxyStates.end(),
                                    [renderer](const auto& entry) { return entry.second.get() == renderer; });
    if (found != g_InlineProxyStates.end()) {
        return found->second.get();
    }
    for (const auto& state : g_RetiredStates) {
        if (state.get() == renderer) {
            return state.get();
        }
    }
    return nullptr;
}

}  // namespace

bool Render(const RenderRequest& request) {
    return RenderWithOutcome(request) == RenderOutcome::kRendered;
}

RenderOutcome RenderWithOutcome(const RenderRequest& request) {
    if (g_ShuttingDown.load(std::memory_order_acquire) || !request.proxySwapChain || !request.presentationQueue ||
        (!request.submitCommandList && !request.submitPreparedCommandLists) ||
        (!request.inlineCompletionMarker && !request.signalFence)) {
        return RenderOutcome::kFailed;
    }

    IDXGISwapChain3* swapChain3Raw = nullptr;
    if (FAILED(request.proxySwapChain->QueryInterface(IID_PPV_ARGS(&swapChain3Raw))) || !swapChain3Raw) {
        return RenderOutcome::kFailed;
    }
    ComPtr<IDXGISwapChain3> swapChain3;
    swapChain3.Attach(swapChain3Raw);
    const UINT backBufferIndex = swapChain3->GetCurrentBackBufferIndex();
    ComPtr<ID3D12Resource> targetResource;
    HRESULT bufferHr = S_OK;
    if (request.targetResource) {
        targetResource = request.targetResource;
    } else {
        bufferHr = swapChain3->GetBuffer(backBufferIndex, IID_PPV_ARGS(&targetResource));
    }
    if (FAILED(bufferHr) || !targetResource) {
        static std::atomic<int> s_getBufferFailureLogCount{0};
        const int logCount = s_getBufferFailureLogCount.fetch_add(1, std::memory_order_relaxed);
        if (logCount < 10 || (logCount % 300) == 0) {
            HookLogImportant("DX12: FSR-suspend owner-queue overlay GetBuffer(%u) failed hr=0x%08X log=%d",
                             backBufferIndex, static_cast<unsigned>(bufferHr), logCount + 1);
        }
        return RenderOutcome::kFailed;
    }

    const D3D12_RESOURCE_DESC desc = targetResource->GetDesc();
    if (!IsDrawableTarget(desc)) {
        return RenderOutcome::kFailed;
    }
    const DXGI_FORMAT rtvFormat = ResolveRtvFormat(desc.Format);

    ComPtr<ID3D12Device> backBufferDevice;
    ComPtr<ID3D12Device> queueDevice;
    std::lock_guard<std::recursive_mutex> lock(g_StateMutex);
    if (g_ShuttingDown.load(std::memory_order_acquire)) {
        return RenderOutcome::kFailed;
    }
    PruneRetiredStates();
    auto& states = request.inlineCompletionMarker ? g_InlineProxyStates : g_ProxyStates;
    // Looked up, not inserted: a request that fails validation must not leave an empty entry for its proxy.
    const auto known = states.find(request.proxySwapChain);
    const RendererState* const knownState = known != states.end() ? known->second.get() : nullptr;
    if (FAILED(targetResource->GetDevice(IID_PPV_ARGS(&backBufferDevice))) || !backBufferDevice ||
        FAILED(request.presentationQueue->GetDevice(IID_PPV_ARGS(&queueDevice))) || !queueDevice ||
        (!(knownState && knownState->HasValidatedQueueDevice(backBufferDevice.Get(), queueDevice.Get())) &&
         !ce::dx12_device_identity::IsOneDevice(
             ce::dx12_device_identity::Compare(backBufferDevice.Get(), queueDevice.Get())))) {
        static std::atomic<int> s_deviceMismatchLogCount{0};
        const int logCount = s_deviceMismatchLogCount.fetch_add(1, std::memory_order_relaxed);
        if (logCount < 10 || (logCount % 300) == 0) {
            HookLogImportant(
                "DX12: FSR-suspend owner-queue overlay rejected queue/device mismatch (queue=%p queueDev=%p "
                "backbuffer=%p bbDev=%p log=%d)",
                request.presentationQueue, queueDevice.Get(), targetResource.Get(), backBufferDevice.Get(),
                logCount + 1);
        }
        return RenderOutcome::kFailed;
    }

    D3D12_FEATURE_DATA_FORMAT_SUPPORT formatSupport = {};
    formatSupport.Format = rtvFormat;
    constexpr D3D12_FORMAT_SUPPORT1 kRequiredFormatSupport = static_cast<D3D12_FORMAT_SUPPORT1>(
        static_cast<UINT>(D3D12_FORMAT_SUPPORT1_RENDER_TARGET) |
        static_cast<UINT>(D3D12_FORMAT_SUPPORT1_BLENDABLE));
    if (FAILED(queueDevice->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &formatSupport,
                                                sizeof(formatSupport))) ||
        (formatSupport.Support1 & kRequiredFormatSupport) != kRequiredFormatSupport) {
        static std::atomic<int> s_formatRejectLogCount{0};
        const int logCount = s_formatRejectLogCount.fetch_add(1, std::memory_order_relaxed);
        if (logCount < 10 || (logCount % 300) == 0) {
            HookLogImportant(
                "DX12: FSR-suspend owner-queue overlay rejected non-renderable/non-blendable backbuffer format "
                "(resourceFmt=%d rtvFmt=%d support1=0x%X log=%d)",
                static_cast<int>(desc.Format), static_cast<int>(rtvFormat),
                static_cast<unsigned>(formatSupport.Support1), logCount + 1);
        }
        return RenderOutcome::kFailed;
    }

    auto& state = states[request.proxySwapChain];
    if (state && !state->Matches(queueDevice.Get(), request.presentationQueue, rtvFormat,
                                 request.inlineCompletionMarker)) {
        RetireState(state, "device/queue/format change");
    }
    auto createState = [&]() -> bool {
        auto replacement = std::make_unique<RendererState>();
        // Allocate the command objects through the device view of their actual submit queue.
        if (!replacement->Initialize(request.proxySwapChain, queueDevice.Get(), request.presentationQueue,
                                     rtvFormat, request.hdr, request.inlineCompletionMarker)) {
            return false;
        }
        state = std::move(replacement);
        return true;
    };
    if (!state) {
        if (!createState()) {
            return RenderOutcome::kFailed;
        }
    } else {
        state->UpdateHdr(request.hdr);
    }
    state->SetValidatedTargetDevice(backBufferDevice.Get());

    const auto result = state->Render(request, targetResource.Get(), backBufferIndex);
    if (result == RendererState::RenderResult::kRenderedCompletionUnknown) {
        RetireState(state, "completion Signal failure");
        return RenderOutcome::kRendered;
    }
    if (result == RendererState::RenderResult::kFailed) {
        RetireState(state, "record/submit failure");
    }
    if (result == RendererState::RenderResult::kBackBufferStillInFlight)
        return RenderOutcome::kBusy;
    return result == RendererState::RenderResult::kRendered ? RenderOutcome::kRendered : RenderOutcome::kFailed;
}

bool EnsureOutputLists(ID3D12CommandQueue* queue, ID3D12Resource* target, OverlayAdapter* overlay) {
    if (!queue || !target || !overlay || g_ShuttingDown.load(std::memory_order_acquire)) {
        return false;
    }
    const D3D12_RESOURCE_DESC desc = target->GetDesc();
    const DXGI_FORMAT format = ResolveRtvFormat(desc.Format);
    std::lock_guard<std::recursive_mutex> lock(g_StateMutex);
    if (g_ShuttingDown.load(std::memory_order_acquire)) {
        return false;
    }
    if (g_CallbackOutputState && g_CallbackOutputState->MatchesOutput(queue, format, overlay)) {
        return true;
    }
    PruneRetiredStates();
    RetireState(g_CallbackOutputState, "callback output queue/format change");
    ComPtr<ID3D12Device> targetDevice;
    ComPtr<ID3D12Device> queueDevice;
    if (!IsDrawableTarget(desc) || FAILED(target->GetDevice(IID_PPV_ARGS(&targetDevice))) ||
        FAILED(queue->GetDevice(IID_PPV_ARGS(&queueDevice))) ||
        !ce::dx12_device_identity::IsOneDevice(
            ce::dx12_device_identity::Compare(targetDevice.Get(), queueDevice.Get()))) {
        return false;
    }
    auto lists = std::make_unique<RendererState>();
    if (!lists->Initialize(nullptr, queueDevice.Get(), queue, format, /*newHdr=*/false,
                           /*newInlineCompletionMarker=*/true, overlay)) {
        return false;
    }
    g_CallbackOutputState = std::move(lists);
    return true;
}

bool PrepareOutput(const OutputRequest& request, PreparedOutput* prepared) {
    if (!prepared || !request.queue || !request.target || (request.swapChain != nullptr) == (request.overlay != nullptr) ||
        g_ShuttingDown.load(std::memory_order_acquire)) {
        return false;
    }
    const D3D12_RESOURCE_DESC desc = request.target->GetDesc();
    std::lock_guard<std::recursive_mutex> lock(g_StateMutex);
    RendererState* state = g_CallbackOutputState.get();
    if (request.swapChain) {
        const auto known = g_InlineProxyStates.find(request.swapChain);
        state = known != g_InlineProxyStates.end() ? known->second.get() : nullptr;
    }
    if (!state || !IsDrawableTarget(desc) || g_ShuttingDown.load(std::memory_order_acquire) ||
        !state->MatchesOutput(request.queue, ResolveRtvFormat(desc.Format), request.overlay)) {
        return false;
    }
    if (request.swapChain) {
        state->UpdateHdr(request.hdr);
    }
    return state->Prepare(request.target, desc, request.drawOverlay, request.graphOutput, prepared);
}

bool SubmitPreparedOutput(const PreparedOutput& prepared, SubmitCommandListCallback submit) {
    if (!submit || g_ShuttingDown.load(std::memory_order_acquire)) {
        return false;
    }
    std::lock_guard<std::recursive_mutex> lock(g_StateMutex);
    RendererState* const state = FindRenderer(prepared.renderer);
    if (!state) {
        return false;
    }
    if (!state->SubmitPrepared(prepared, submit)) {
        state->DiscardPrepared(prepared);
        return false;
    }
    return true;
}

bool PaintOutputCopy(const OutputRequest& request, ID3D12GraphicsCommandList* list, ID3D12Resource* copy,
                     PreparedOutput* painted) {
    if (!painted || !list || !copy || !request.swapChain || g_ShuttingDown.load(std::memory_order_acquire)) {
        return false;
    }
    const D3D12_RESOURCE_DESC desc = copy->GetDesc();
    std::lock_guard<std::recursive_mutex> lock(g_StateMutex);
    const auto known = g_InlineProxyStates.find(request.swapChain);
    if (known == g_InlineProxyStates.end() || !IsDrawableTarget(desc) ||
        !known->second->MatchesOutput(request.queue, ResolveRtvFormat(desc.Format), nullptr)) {
        return false;
    }
    known->second->UpdateHdr(request.hdr);
    return known->second->Paint(list, copy, desc, request.graphOutput, painted);
}

void DiscardPreparedOutput(const PreparedOutput& prepared) {
    if (g_ShuttingDown.load(std::memory_order_acquire)) {
        return;
    }
    std::lock_guard<std::recursive_mutex> lock(g_StateMutex);
    if (RendererState* const state = FindRenderer(prepared.renderer)) {
        state->DiscardPrepared(prepared);
        PruneRetiredStates();
    }
}

OutputProgress ProgressOf(const PreparedOutput& submitted) {
    if (g_ShuttingDown.load(std::memory_order_acquire)) {
        return OutputProgress::kUnknown;
    }
    std::lock_guard<std::recursive_mutex> lock(g_StateMutex);
    const RendererState* const state = FindRenderer(submitted.renderer);
    if (!state) {
        return OutputProgress::kUnknown;
    }
    return state->HasCompleted(submitted) ? OutputProgress::kCompleted : OutputProgress::kPending;
}

bool HasCompletedInlineRender(void* proxySwapChain) {
    if (!proxySwapChain || g_ShuttingDown.load(std::memory_order_acquire)) {
        return false;
    }
    std::lock_guard<std::recursive_mutex> lock(g_StateMutex);
    const auto it = g_InlineProxyStates.find(proxySwapChain);
    return it != g_InlineProxyStates.end() && it->second && it->second->HasCompletedInlineRender();
}

void ResetInlineCompletionProof(void* proxySwapChain) {
    if (!proxySwapChain || g_ShuttingDown.load(std::memory_order_acquire)) {
        return;
    }
    std::lock_guard<std::recursive_mutex> lock(g_StateMutex);
    const auto it = g_InlineProxyStates.find(proxySwapChain);
    if (it != g_InlineProxyStates.end() && it->second) {
        it->second->ResetInlineCompletionProof();
    }
}

void RetireProxy(void* proxySwapChain, const char* reason) {
    if (!proxySwapChain) {
        return;
    }
    std::lock_guard<std::recursive_mutex> lock(g_StateMutex);
    PruneRetiredStates();
    for (auto* states : {&g_ProxyStates, &g_InlineProxyStates}) {
        const auto it = states->find(proxySwapChain);
        if (it != states->end()) {
            RetireState(it->second, reason ? reason : "FFX proxy retired");
            states->erase(it);
            HookLog("DX12: FFX overlay renderer retired for swapchain %p (%s)", proxySwapChain,
                    reason ? reason : "FFX proxy retired");
        }
    }
    PruneRetiredStates();
}

void RetireAllForNativeFSRTeardown(const char* reason) {
    if (g_ShuttingDown.load(std::memory_order_acquire)) {
        return;
    }

    const char* const retireReason = reason && reason[0] ? reason : "native FSR teardown";
    std::vector<void*> keys;
    {
        std::lock_guard<std::recursive_mutex> lock(g_StateMutex);
        PruneRetiredStates();
        // They pin no swapchain, only the presentation queue; the next FSR session has its own.
        RetireState(g_CallbackOutputState, retireReason);
        keys.reserve(g_ProxyStates.size() + g_InlineProxyStates.size());
        for (const auto* states : {&g_ProxyStates, &g_InlineProxyStates}) {
            // NOLINTNEXTLINE(bugprone-nondeterministic-pointer-iteration-order) - teardown retires every state independently
            for (const auto& entry : *states) {
                if (entry.second && std::find(keys.begin(), keys.end(), entry.first) == keys.end()) {
                    keys.push_back(entry.first);
                }
            }
        }
    }

    size_t retired = 0;
    for (void* key : keys) {
        std::lock_guard<std::recursive_mutex> lock(g_StateMutex);
        for (auto* states : {&g_ProxyStates, &g_InlineProxyStates}) {
            const auto it = states->find(key);
            if (it == states->end() || !it->second) {
                continue;
            }
            RetireState(it->second, retireReason);
            states->erase(it);
            ++retired;
        }
    }
    if (retired != 0) {
        HookLogImportant(
            "DX12: Retired %zu FSR-suspend overlay renderer state(s) at the native-FSR teardown boundary (%s) — "
            "no command-list/backbuffer references survive the FFX swapchain teardown",
            retired, retireReason);
    }
}

void Shutdown(const char* reason) {
    g_ShuttingDown.store(true, std::memory_order_release);
    std::lock_guard<std::recursive_mutex> lock(g_StateMutex);
    for (auto* states : {&g_ProxyStates, &g_InlineProxyStates}) {
        // NOLINTNEXTLINE(bugprone-nondeterministic-pointer-iteration-order) - shutdown retires every state independently
        for (auto& [proxy, state] : *states) {
            (void)proxy;
            RetireState(state, reason ? reason : "shutdown");
        }
        states->clear();
    }
    RetireState(g_CallbackOutputState, reason ? reason : "shutdown");

    size_t abandoned = 0;
    for (auto& state : g_RetiredStates) {
        // Device removal makes completion impossible but releases are safe. A healthy incomplete queue is never
        // waited here (Shutdown may run under loader-sensitive teardown); intentionally leak that tiny terminal
        // state rather than block or release GPU-referenced resources.
        if (state && !state->IsGpuComplete() && state->DeviceHealthy()) {
            // NOLINTNEXTLINE(bugprone-unused-return-value) - intentional ownership abandonment on device-removal teardown
            (void)state.release();
            ++abandoned;
        }
    }
    g_RetiredStates.clear();
    if (abandoned != 0) {
        HookLogImportant(
            "DX12: Abandoned %zu in-flight FSR-suspend overlay state(s) during %s to avoid blocking or releasing "
            "GPU-referenced resources (terminating=%d)",
            abandoned, reason ? reason : "shutdown", IsProcessTerminating() ? 1 : 0);
    }
}

}  // namespace ce::dx12_ffx_suspend_overlay
