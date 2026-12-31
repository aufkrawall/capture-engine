#include "dxgi_swapchain_wrap_internal.h"

#include "dxgi_destruction_callback_context.h"

namespace {

// ID3DDestructionNotifier's IID as d3dcommon.h declares it
// ({A06EB39A-50DA-425B-8C31-4EECD6C270F3}, MIDL_INTERFACE("a06eb39a-50da-425b-8c31-4eecd6c270f3")). The 10.0.19041
// SDK this tree builds against does not declare it, so each user spells it - and only this value answers the QI. The
// one this wrapper carried ({A05C8C18-92DB-4B35-944B-E3083333C2A0}) never did: no destruction callback was ever
// registered, so an application that released a swapchain without a ResizeBuffers left an address this wrapper could
// still AddRef after DXGI had freed the chain. dx11_pre_third_party_capture.cpp and dx12_pre_third_party_capture.cpp
// carry the same value, and tests/test_dx12_pre_third_party_capture_wiring.cpp pins it.
constexpr GUID kDestructionNotifierGuid = {
    0xa06eb39a, 0x50da, 0x425b, {0x8c, 0x31, 0x4e, 0xec, 0xd6, 0xc2, 0x70, 0xf3}};

// Windows COM ID3DDestructionNotifier (d3dcommon.h) uses STDMETHODCALLTYPE (__stdcall).
// Omitting STDMETHODCALLTYPE defaults virtual methods to __thiscall on x86, passing `this`
// in ECX while dxgi.dll reads `this` from [esp+4] and dereferences pCallbackFn as the
// swapchain pointer (crashing in RtlAcquireSRWLockExclusive on x86).
struct ID3DDestructionNotifierLocal : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE RegisterDestructionCallback(void* pCallbackFn, void* pData,
                                                                  UINT* pCookie) = 0;
    virtual HRESULT STDMETHODCALLTYPE UnregisterDestructionCallback(UINT Cookie) = 0;
};

}  // namespace

void CWrapDXGISwapChain::DetectSwapChainState() {
    if (!m_pReal)
        return;

    DXGI_SWAP_CHAIN_DESC desc = {};
    if (SUCCEEDED(m_pReal->GetDesc(&desc))) {
        m_hWnd = desc.OutputWindow;
        m_State.isFullscreen = !desc.Windowed;
        m_State.format = desc.BufferDesc.Format;
        m_State.width = desc.BufferDesc.Width;
        m_State.height = desc.BufferDesc.Height;

        // Detect flip model for FSR FG compatibility
        m_FlipModel.active =
            (desc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD || desc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL);
        m_FlipModel.native = m_FlipModel.active;

        WrapperLog(
            "SwapChain: Detected state - %dx%d, FlipModel=%d, "
            "Fullscreen=%d, Format=%d",
            m_State.width, m_State.height, m_FlipModel.active, m_State.isFullscreen, m_State.format);
    }

    // Get frame latency if available (SwapChain2+)
    if (m_pReal2) {
        m_pReal2->GetMaximumFrameLatency(&m_State.frameLatency);
    }
}

void WINAPI CWrapDXGISwapChain::DestructionCallback(void* pData) {
    // Process teardown: Windows can have terminated a thread while it held the context mutex
    // (or mid-dispatch, so the in-flight count never drains), and DXGI dispatches this from
    // other modules' detach routines under the loader lock - locking the mutex here would
    // hang the process. Leave reclamation to Windows. The wrapper destructor skips the
    // context on the same IsProcessTerminating() condition, so the still-registered context
    // is never dereferenced after the wrapper's memory is freed.
    if (IsProcessTerminating())
        return;
    // pData is the independently owned callback context, never the raw wrapper: on the
    // final-Release path the destructor deliberately skips unregistering, and foreign
    // references (RTSS/Steam) can pin the real chain past the wrapper's deletion, so DXGI can
    // dispatch this callback into freed wrapper memory. The context turns that dispatch into
    // a safe no-op; while the wrapper is alive the body keeps today's behavior (nulling
    // m_pReal etc., needed for FSR FG swapchain recreation).
    auto* context = static_cast<ce::swapchain_destruction::CallbackContext<CWrapDXGISwapChain>*>(pData);
    if (!context)
        return;
    context->Dispatch([ ](CWrapDXGISwapChain* pSwapChain) {
        WrapperLog("SwapChain: DestructionCallback for wrapper %p", pSwapChain);

        // DXGI runs this callback once the real swapchain's reference count has
        // reached zero, so nothing can still be using it through a reference:
        // Present() holds its own COM reference for the whole call, and every
        // mirrored wrapper reference has already been released. There is
        // nothing to wait for. (This used to poll Sleep(1) up to 100 times on
        // m_RealSwapchainRefs, which Present never touches, stalling the
        // releasing thread during frame-generation swapchain recreation.) A
        // count above the in-flight final release means a reference was
        // released around the wrapper; record it for diagnosis.
        const int mirroredRefs = pSwapChain->m_RealSwapchainRefs.load(std::memory_order_acquire);
        if (mirroredRefs > 1) {
            WrapperLog(
                "SwapChain: DestructionCallback with %d mirrored wrapper reference(s) outstanding for wrapper %p; "
                "a reference to the real swapchain was released outside the wrapper",
                mirroredRefs, pSwapChain);
        }

        // CRITICAL FIX: Lock mutex before modifying swapchain pointers
        // This prevents race conditions with Present() running on another thread
        std::lock_guard<std::mutex> lock(pSwapChain->m_ResourceLock);

        // Mark that the real swapchain is being destroyed
        // This happens when FSR FG creates a new swapchain
        pSwapChain->m_SwapchainDestroyed.store(true);  // Mark as destroyed

        // CRITICAL: Null out the real swapchain pointer to prevent use-after-free
        // The wrapper will be cleaned up when its ref count reaches 0
        pSwapChain->m_pReal = nullptr;
        pSwapChain->m_pReal1 = nullptr;
        pSwapChain->m_pReal2 = nullptr;
        pSwapChain->m_pReal3 = nullptr;
        pSwapChain->m_pReal4 = nullptr;
        pSwapChain->m_pRealCached = nullptr;
        WrapperLog(
            "SwapChain: Real swapchain pointers nulled out for wrapper %p (mutex protected, mirroredRefs=%d)",
            pSwapChain, mirroredRefs);
    });
}

HRESULT CWrapDXGISwapChain::RegisterDestructionCallback() {
    if (!m_pReal)
        return E_FAIL;

    // Try to register for destruction notification (requires DXGI 1.4+ / Windows 10).
    ID3DDestructionNotifierLocal* pNotifier = nullptr;
    if (SUCCEEDED(m_pReal->QueryInterface(kDestructionNotifierGuid, reinterpret_cast<void**>(&pNotifier))) &&
        pNotifier) {
        // The context is owned independently of the wrapper (see
        // dxgi_destruction_callback_context.h): DXGI keeps the pData pointer until the chain
        // is destroyed or the registration is removed, and on the final-Release path the
        // destructor deliberately does not unregister, so the registration can outlive the
        // wrapper.
        auto* context = new ce::swapchain_destruction::CallbackContext<CWrapDXGISwapChain>(this);
        HRESULT hr = pNotifier->RegisterDestructionCallback(reinterpret_cast<void*>(&DestructionCallback), context,
                                                            &m_DestructionCookie);
        pNotifier->Release();
        if (SUCCEEDED(hr)) {
            m_DestructionCallbackContext = context;
            WrapperLog("SwapChain: Registered destruction callback (cookie=%u)", m_DestructionCookie);
        } else {
            // No registration exists: drop both holds (wrapper + registration) so the context
            // is freed immediately.
            context->ReleaseWrapperHold(/*registrationGone=*/true);
            WrapperLog("SwapChain: RegisterDestructionCallback failed (hr=0x%08lX)", hr);
        }
        return hr;
    }
    return E_NOTIMPL;
}

void CWrapDXGISwapChain::EnsurePromoted() {
    if (m_Promoted || !m_pReal)
        return;
    PromoteInterfaces();
    m_Promoted = true;
}

CWrapDXGISwapChain::~CWrapDXGISwapChain() {
    // SAFETY: Check if destructor has already run (prevents double-free during
    // shutdown)
    if (m_DestructorCalled.exchange(true, std::memory_order_acq_rel)) {
        // Destructor already ran, don't access any members
        WrapperLog(
            "SwapChain: Destructor called again on already-destroyed "
            "wrapper %p - skipping",
            this);
        return;
    }

    // Process teardown: other threads can already be terminated - one of them possibly while
    // holding the callback context's mutex or mid-dispatch - so Invalidate() could wait
    // forever under the loader lock, and the cleanup below calls into DXGI that may be
    // partially torn down. Leave reclamation to Windows and skip everything, including the
    // context invalidation and hold release; the callback entry no-ops on the same
    // IsProcessTerminating() condition, so the still-registered context is never dereferenced
    // after this wrapper's memory is freed. No logging here either: this can run under the
    // loader lock during DLL detach, where file I/O can deadlock (same rule as
    // swapchain_lifetime_witness's NoteDestroyed). (The cooperative-shutdown path below is
    // different: the game keeps running there, so it still invalidates to make late
    // dispatches no-ops.)
    if (IsProcessTerminating())
        return;

    // Invalidate the destruction-callback context before touching anything else. The wrapper's
    // memory is freed when this destructor returns, but DXGI can still dispatch the registered
    // callback afterwards: on the final-Release path the unregister below is deliberately
    // skipped, and foreign overlays (RTSS/Steam) can hold references that pin the real chain
    // past this destruction (session 20260813_211734: 3 foreign refs remained). The chain's
    // eventual destruction would then call DestructionCallback with the freed wrapper as
    // pData - a use-after-free. The independently owned context makes that dispatch a safe
    // no-op. Invalidate() also waits out any callback body already running on another thread,
    // so no body can touch this wrapper after this point (that drain additionally removes the
    // old unlocked member reads below racing an in-flight body).
    auto* destructionContext = m_DestructionCallbackContext;
    if (destructionContext) {
        destructionContext->Invalidate();
    }

    // SAFETY: Check global shutdown flag - during shutdown we skip cleanup to
    // avoid crashes
    if (dxgi_swapchain_wrap_g_WrapperShutdown.load(std::memory_order_acquire)) {
        WrapperLog(
            "SwapChain: Destructor called during shutdown on wrapper %p - "
            "skipping cleanup",
            this);
        if (destructionContext) {
            // Shutdown skips the DXGI unregister (loader lock, possibly freed DXGI state), so
            // the registration hold stays with DXGI and the context lives until the chain is
            // destroyed or the process exits; the invalidated dispatch is a no-op.
            destructionContext->ReleaseWrapperHold(/*registrationGone=*/false);
            m_DestructionCallbackContext = nullptr;
        }
        return;
    }

    const bool wrapperReleasing = m_Releasing.load(std::memory_order_acquire);
    WrapperLog("SwapChain: Destroying wrapper %p (real=%p releasing=%d cookie=%u)", this, m_pReal,
               wrapperReleasing ? 1 : 0, m_DestructionCookie);
    DXGIShared::NoteSwapChainEnded(this);
    if (!m_StreamlineRuntimeNonRetaining && m_pReal)
        DXGIShared::NoteSwapChainEnded(m_pReal);

    // Unregister destruction callback if registered. The Streamline-runtime (non-retaining)
    // wrapper never registers one: it borrows the runtime's CreateSwapChain reference, so the
    // real swapchain cannot be destroyed while the wrapper is alive and the callback could
    // never fire.
    bool destructionCallbackUnregistered = false;
    if (!m_StreamlineRuntimeNonRetaining) {
        if (ce::dx12_overlay_policy::ShouldUnregisterSwapchainDestructionCallbackDuringWrapperDestructor(
                wrapperReleasing, m_pReal != nullptr, m_DestructionCookie != 0)) {
            WrapperLog("SwapChain: Unregistering destruction callback (wrapper=%p cookie=%u)", this,
                       m_DestructionCookie);
            ID3DDestructionNotifierLocal* pNotifier = nullptr;
            if (SUCCEEDED(m_pReal->QueryInterface(kDestructionNotifierGuid, reinterpret_cast<void**>(&pNotifier))) &&
                pNotifier) {
                // Only a succeeded unregister proves DXGI will never dispatch again; on
                // failure the registration hold stays with DXGI and a later dispatch no-ops
                // on the invalidated context.
                destructionCallbackUnregistered =
                    SUCCEEDED(pNotifier->UnregisterDestructionCallback(m_DestructionCookie));
                pNotifier->Release();
            }
        } else if (m_DestructionCookie != 0 && m_pReal) {
            WrapperLog(
                "SwapChain: Skipping destruction callback unregister during releasing destruction "
                "(wrapper=%p real=%p cookie=%u)",
                this, m_pReal, m_DestructionCookie);
        }
    }

    WrapperLog("SwapChain: Unregistering wrapper state (wrapper=%p)", this);
    WrapperStateManager::Get().UnregisterSwapchain(this);
    CleanupOverlayResources();
    if (m_pD3D12Queue) {
        WrapperLog("SwapChain: Releasing stored D3D12 queue (wrapper=%p queue=%p)", this, m_pD3D12Queue);
        m_pD3D12Queue->Release();
    }
    // CRITICAL FIX: Null out all real swapchain pointers BEFORE releasing them.
    // If another thread calls forwarding methods on this wrapper (e.g.
    // SetPrivateData) during destruction, m_pReal==nullptr is caught by guards
    // instead of accessing already-freed memory.
    IDXGISwapChain* pRealToFree = m_pReal ? m_pReal : m_pRealCached;
    m_pReal = nullptr;
    m_pRealCached = nullptr;
    // Save interface pointers for release after nulling
    IDXGISwapChain1* pReal1ToFree = m_pReal1;
    IDXGISwapChain2* pReal2ToFree = m_pReal2;
    IDXGISwapChain3* pReal3ToFree = m_pReal3;
    IDXGISwapChain4* pReal4ToFree = m_pReal4;
    m_pReal1 = nullptr;
    m_pReal2 = nullptr;
    m_pReal3 = nullptr;
    m_pReal4 = nullptr;
    // Take one diagnostic reference of our own BEFORE releasing anything CE owns. The releases
    // below routinely drop the last reference on the real chain (with a ReShade/OptiScaler-style
    // proxy its refcount equals exactly the promoted-interface references), and everything the
    // destructor still wants to report — residual refcount, vtable-slot owners, lifetime
    // attribution — would then run against freed memory. That is unguardable: a freed heap block
    // stays MEM_COMMIT with a plausible vtable, so an AddRef/Release "probe" resurrects the corpse
    // and destroys it a second time (session 20260819_000437: OptiScaler's proxy destructor re-ran
    // from here and freed already-freed pointers, STATUS_HEAP_CORRUPTION on game close). This
    // reference keeps the chain provably alive until the destructor is done with it, and its own
    // Release at the very end reports the references that still pin the chain.
    const bool holdDiagnosticReference =
        ce::dx12_overlay_policy::ShouldHoldRealSwapchainDiagnosticReferenceDuringWrapperDestructor(
            pRealToFree != nullptr, m_StreamlineRuntimeNonRetaining,
            pReal1ToFree != nullptr || pReal2ToFree != nullptr || pReal3ToFree != nullptr ||
                pReal4ToFree != nullptr,
            ce::dx12_overlay_policy::ShouldReleaseRealSwapchainWrapperReferenceDuringWrapperDestructor(
                wrapperReleasing, pRealToFree != nullptr, m_StreamlineRuntimeNonRetaining));
    if (holdDiagnosticReference) {
        ScopedAvGuard guard;
        pRealToFree->AddRef();
    }
    // Release interface references (nulled above, so no thread can see them)
    if (pReal4ToFree && !m_StreamlineRuntimeNonRetaining) {
        WrapperLog("SwapChain: Releasing promoted IDXGISwapChain4 (wrapper=%p real4=%p)", this, pReal4ToFree);
        pReal4ToFree->Release();
    }
    if (pReal3ToFree && !m_StreamlineRuntimeNonRetaining) {
        WrapperLog("SwapChain: Releasing promoted IDXGISwapChain3 (wrapper=%p real3=%p)", this, pReal3ToFree);
        pReal3ToFree->Release();
    }
    if (pReal2ToFree && !m_StreamlineRuntimeNonRetaining) {
        WrapperLog("SwapChain: Releasing promoted IDXGISwapChain2 (wrapper=%p real2=%p)", this, pReal2ToFree);
        pReal2ToFree->Release();
    }
    if (pReal1ToFree && !m_StreamlineRuntimeNonRetaining) {
        WrapperLog("SwapChain: Releasing promoted IDXGISwapChain1 (wrapper=%p real1=%p)", this, pReal1ToFree);
        pReal1ToFree->Release();
    }
    // Remove wrapper↔real mapping and release final reference
    if (pRealToFree) {
        if (ce::dx12_overlay_policy::ShouldClearSwapchainWrapperPrivateDataDuringWrapperDestructor(wrapperReleasing,
                                                                                                   true)) {
            WrapperLog("SwapChain: Clearing wrapper private-data marker (wrapper=%p real=%p)", this, pRealToFree);
            ScopedAvGuard guard;
            pRealToFree->SetPrivateData(IID_CWrapDXGISwapChain, 0, nullptr);
        } else {
            WrapperLog(
                "SwapChain: Skipping private-data clear during releasing destruction "
                "(wrapper=%p real=%p)",
                this, pRealToFree);
        }
        if (ce::dx12_overlay_policy::ShouldReleaseRealSwapchainWrapperReferenceDuringWrapperDestructor(
                wrapperReleasing, pRealToFree != nullptr, m_StreamlineRuntimeNonRetaining)) {
            WrapperLog("SwapChain: Releasing real swapchain final %s reference (wrapper=%p real=%p)",
                       m_StreamlineRuntimeNonRetaining ? "borrowed" : "wrapper", this, pRealToFree);
            pRealToFree->Release();
        } else {
            WrapperLog(
                "SwapChain: Skipping real swapchain final wrapper release (wrapper=%p real=%p) - the mirrored "
                "release path already consumed the base reference; releasing it again would over-release a "
                "factory-proxy swapchain",
                this, pRealToFree);
        }
    }
    // CRITICAL FIX: Always release device reference, even if swapchain was
    // destroyed
    if (m_pDevice) {
        WrapperLog("SwapChain: Releasing stored device (wrapper=%p device=%p)", this, m_pDevice);
        m_pDevice->Release();
    }

    // Diagnostic: report how many references still pin the real chain after this destructor released
    // everything CE owns. A foreign overlay tracking the swapchain (RTSS/Steam per-swapchain Present
    // bookkeeping) keeps refs CE cannot release; DXGI's per-HWND flip-model rule then fails the
    // replacement create with E_ACCESSDENIED (session 20260813_211734: 3 foreign refs remained after the
    // game and CE released everything). Every read below happens while the diagnostic reference taken
    // above is still held, so the chain cannot be freed underneath them.
    if (holdDiagnosticReference) {
        static std::atomic<int> s_postDestructionProbeLogCount{0};
        const int probeLogCount = s_postDestructionProbeLogCount.fetch_add(1, std::memory_order_relaxed);
        if (probeLogCount < 12 || (probeLogCount % 256) == 0) {
            ULONG refsIncludingDiagnostic = 0;
            {
                ScopedAvGuard guard;
                pRealToFree->AddRef();
                refsIncludingDiagnostic = pRealToFree->Release();
            }
            // The probe pair is net-zero, so what is left is the foreign references plus the one
            // diagnostic reference this destructor still holds. Discount that one, so the reported
            // number keeps its old meaning: references CE does not own.
            const ULONG liveRefs = refsIncludingDiagnostic > 0 ? refsIncludingDiagnostic - 1 : 0;
            WrapperLog(
                "SwapChain: post-destruction real refcount=%u (CE tracked=%d) wrapper=%p real=%p — "
                "nonzero means foreign refs still pin this chain",
                liveRefs, m_RealSwapchainRefs.load(), this, pRealToFree);
            if (liveRefs > 0) {
                LogSwapChainLifetimeDiagnostics(pRealToFree, "post-destruction");
            }
            FinishSwapchainLifetimeAttribution(pRealToFree);
        }
        // Drop the diagnostic reference LAST. Its return value is the authoritative residual count,
        // and it is the only sound observation anyone will ever get about this chain: afterwards CE
        // owns nothing, the chain may already be freed, and the raw pointer must never be
        // dereferenced again — not by a refcount probe, not by a vtable read.
        ULONG residualRefs = 0;
        {
            ScopedAvGuard guard;
            residualRefs = pRealToFree->Release();
        }
        ce::swapchain_liveness::NoteCeReleasedLastOwnedReference(pRealToFree, residualRefs);
    } else if (pRealToFree && !m_StreamlineRuntimeNonRetaining) {
        WrapperLog(
            "SwapChain: post-destruction refcount probe skipped (wrapper=%p real=%p) - CE holds no "
            "reference on the real chain, so any probe could touch freed memory",
            this, pRealToFree);
    }

    // Last context operation: drop the wrapper's hold on the callback context (and the
    // registration's hold too when the unregister above succeeded). The context may be deleted
    // by this call - when the registration is still live it stays alive until DXGI dispatches
    // the (now no-op) callback or the process exits - so nothing may touch it afterwards.
    if (destructionContext) {
        destructionContext->ReleaseWrapperHold(destructionCallbackUnregistered);
        m_DestructionCallbackContext = nullptr;
    }
}

void CWrapDXGISwapChain::CleanupOverlayResources() {
    // Atomic update - no mutex needed for simple flag

    m_OverlayResourcesValid.store(false, std::memory_order_release);
}
