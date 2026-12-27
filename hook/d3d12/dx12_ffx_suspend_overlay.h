#pragma once

#include <d3d12.h>
#include <dxgi.h>

#include <cstddef>
#include <cstdint>

#include "hook/overlay/dx12_draw_record.h"
#include "hook/overlay/graph_scroll_policy.h"

class OverlayAdapter;

namespace ce::dx12_ffx_suspend_overlay {

using SubmitCommandListCallback = bool (*)(ID3D12CommandQueue* queue, ID3D12CommandList* commandList);
using SubmitPreparedCommandListsCallback = bool (*)(ID3D12CommandQueue* queue,
                                                   ID3D12CommandList* postProcess,
                                                   ID3D12CommandList* overlay);
using SignalFenceCallback = HRESULT (*)(ID3D12CommandQueue* queue, ID3D12Fence* fence, UINT64 value);

struct RenderRequest {
    IDXGISwapChain* proxySwapChain = nullptr;
    ID3D12CommandQueue* presentationQueue = nullptr;
    // Null selects the proxy's current replacement backbuffer (suspension route). A non-null target selects
    // an already-retained replacement backbuffer or the registered FFX UI resource while keeping the same
    // owner-queue ordering.
    ID3D12Resource* targetResource = nullptr;
    D3D12_RESOURCE_STATES targetState = D3D12_RESOURCE_STATE_PRESENT;
    bool clearTransparent = false;
    // False records only the requested clear/transitions, or only the inline completion marker when clear is
    // also false. The FSR handoffs use a marker-only submit to prove the new route before it may blend pixels.
    bool renderOverlay = true;
    // With renderOverlay false: this output's overlay was prepared for its Present (PrepareOutput).
    bool overlayAtPresent = false;
    GraphOutputContext graphOutput;
    // True only when targetResource (or the proxy's current backbuffer) is a final presented output backbuffer
    // owned by this route. Must remain false for FFX UI textures and marker-only activation probes.
    bool applyPostProcess = false;
    const char* routeName = "suspend-backbuffer";
    SubmitCommandListCallback submitCommandList = nullptr;
    SignalFenceCallback signalFence = nullptr;
    // An overlay-free recording copies after post-processing but before CE.
    // Both prepared lists still join the same existing runtime ECL batch.
    SubmitPreparedCommandListsCallback submitPreparedCommandLists = nullptr;
    bool separatePostProcess = false;
    // For a screenshot, submit the already recorded composite only after the
    // reserved overlay slot has been acquired and its list is ready.
    ID3D12CommandList* precedingCommandList = nullptr;
    // Record a GPU completion marker at the tail of the overlay command list instead of adding a queue Signal.
    // The no-callback route appends that list to an existing foreign ECL batch; the app-callback topmost route
    // submits it normally below the foreign Present chain. Both share this renderer so callback routing cannot
    // trigger a second PSO/upload/font initialization, while the marker protects allocator/upload slot reuse
    // and target lifetime without perturbing AMD's queue with an extra Signal.
    bool inlineCompletionMarker = false;
    // Diagnostic/contract distinction only: true means submitCommandList joins an already-active foreign ECL
    // call rather than issuing CE's ordinary owner-queue ECL call.
    bool embeddedInExistingBatch = false;
    bool hdr = false;
    // Selects the renderer's reserved slot instead of the backbuffer-indexed slot. For CE-owned targets that are not
    // presented outputs - the FSR screenshot copy and the transparent retirement of CE's substitute UI texture -
    // which must never share allocator or upload state with an overlay output still in flight, nor take the slot
    // the same frame's backbuffer overlay needs. A reserved slot still in flight refuses the render; it never waits.
    bool reservedSlot = false;
};

// Renders immediately before the game calls the FFX proxy Present. The command list is submitted on the
// target-compatible owner queue (the exact FFX queue or a validated real queue beneath its Streamline wrapper),
// so queue order provides the handoff into Present without a CPU wait or foreign-queue access.
bool Render(const RenderRequest& request);
enum class RenderOutcome { kRendered, kBusy, kFailed };
RenderOutcome RenderWithOutcome(const RenderRequest& request);

// An overlay recorded while the runtime composes an output and submitted only at that output's Present, above whatever
// else drew in between (dx12_hook_fsr_layer_order.cpp). Nothing here keeps a swapchain or a back buffer alive.
struct OutputRequest {
    // Exactly one of the two. The swapchain selects the final-batch route's own renderer, which has to exist already;
    // the adapter draws for the present callback, through lists EnsureOutputLists created.
    IDXGISwapChain* swapChain = nullptr;
    OverlayAdapter* overlay = nullptr;
    ID3D12CommandQueue* queue = nullptr;  // owns the target's swapchain
    ID3D12Resource* target = nullptr;     // the back buffer the output is composed into, presented next
    bool hdr = false;                     // final-batch route only: the adapter's owner sets its own
    GraphOutputContext graphOutput;
    bool drawOverlay = true;  // false: only the completion marker, which changes no pixel
};
struct PreparedOutput {
    const void* renderer = nullptr;  // null: nothing is prepared
    size_t slot = 0;
    uint32_t marker = 0;
    ID3D12Resource* target = nullptr;  // identity
    CustomOverlay::DX12DrawRecord draw;
};
// The command lists `overlay` needs to draw a callback output at its Present. Cheap once they exist.
bool EnsureOutputLists(ID3D12CommandQueue* queue, ID3D12Resource* target, OverlayAdapter* overlay);
// False when the overlay has to be drawn right away instead; nothing is pending then.
bool PrepareOutput(const OutputRequest& request, PreparedOutput* prepared);
// Every successful PrepareOutput ends in one of these. A renderer retired in between still submits: its lists are
// complete, and the Present they belong to is running. False: not submitted, and discarded.
bool SubmitPreparedOutput(const PreparedOutput& prepared, SubmitCommandListCallback submit);
void DiscardPreparedOutput(const PreparedOutput& prepared);
// How far the GPU got with a submitted output. Unknown once its renderer is gone.
enum class OutputProgress { kPending, kCompleted, kUnknown };
OutputProgress ProgressOf(const PreparedOutput& submitted);
// The same overlay drawn into `list`, onto `copy` (R8/R10/FP16 like the output, in COMMON): the recording's copy of an
// output whose own overlay follows at the Present. The final-batch renderer only, whose queue `list` has to go to.
// Discard `painted` when it does not; nothing else has to be done once it was submitted.
bool PaintOutputCopy(const OutputRequest& request, ID3D12GraphicsCommandList* list, ID3D12Resource* copy,
                     PreparedOutput* painted);

// Latches true after at least one inline-marker submission for this swapchain key reaches its command-list tail
// on the GPU. Later in-flight outputs do not erase that route proof; their allocator/upload slots are guarded
// independently. Used to hand overlay ownership away from the FFX UI texture only after real GPU completion.
bool HasCompletedInlineRender(void* proxySwapChain);

// Invalidates only the route-activation latch when the learned ECL signature changes or an expected append is
// missed. In-flight slot markers and retained resources remain intact; the next route must complete a fresh
// marker-only probe before it can retire the UI baseline again.
void ResetInlineCompletionProof(void* proxySwapChain);

// Retire resources tied to one proxy when its FFX swapchain context is destroyed/rebound. In-flight resources
// remain referenced until their queue fence or inline marker completes; this never waits on the Present thread.
// Keying by proxy avoids tearing down a new context that legitimately shares the same game queue with an older
// context.
void RetireProxy(void* proxySwapChain, const char* reason);

// Retires every live renderer state. Used at native-FSR teardown boundaries (explicit Streamline enable prep
// and FFX context destruction) so the below-foreign-chain state — keyed by the presented FFX swapchain rather
// than the registered game-facing proxy — cannot keep command lists/backbuffer references alive across the FFX
// swapchain teardown (the documented E_ACCESSDENIED boundary for the game's resize/present).
void RetireAllForNativeFSRTeardown(const char* reason);

// Called during DX12 hook teardown. Incomplete healthy-queue state is intentionally abandoned rather than
// blocking or releasing objects still referenced by the GPU.
void Shutdown(const char* reason);

}  // namespace ce::dx12_ffx_suspend_overlay
