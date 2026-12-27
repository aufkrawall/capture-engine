#pragma once

#include "hook/overlay/graph_scroll_policy.h"

struct ID3D12CommandQueue;
struct ID3D12Resource;
struct IDXGISwapChain;

// Keeps CE's overlay above overlays hooked into the Present chain under FSR frame generation, on every route: AMD's
// present callback, the final-batch route (dx12_hook_ffx_topmost_batch.cpp), and the game's own back buffer while
// frame generation is paused (dx12_hook_ffx_proxy_present.cpp).
//
// The overlay is recorded where it always was, while AMD composes the output. While such an overlay draws, that list
// is submitted only when the output's Present reaches CE - below the Present chain, so after everything the chain
// drew - instead of with the composition. Whatever can fail does so at the composition, where the overlay can still be
// drawn as before: a list without pixels goes first, and only once the GPU completed it does the overlay rely on that
// way. When and why it may wait: dx12_overlay_policy/fsr_layer_order.h.
//
// All state belongs to the calling thread: AMD composes an output and presents it on the same one.

// The composition of an output. `atPresent`: the overlay was recorded and follows at the Present; the caller draws
// none. The recording's copy of a final-batch output then follows there as well (`copyAtPresent`), or stays with the
// composition, before the other overlays, and needs CE's overlay drawn onto it (`paintCopy`).
struct DX12FsrOverlayPlacement {
    bool atPresent = false;
    bool copyAtPresent = false;
    bool paintCopy = false;
};

// Present callback route: `output` is the back buffer the callback composes into.
DX12FsrOverlayPlacement DX12_PlaceFsrCallbackOverlay(ID3D12Resource* output, GraphOutputContext graphOutput);

struct DX12FsrFinalBatchOutput {
    IDXGISwapChain* swapChain = nullptr;  // presented next, its renderer already warm
    ID3D12CommandQueue* queue = nullptr;  // owns its buffers
    bool hdr = false;
    bool frameAttributed = false;  // NoteDX12OverlayRendered
    GraphOutputContext graphOutput;
};
DX12FsrOverlayPlacement DX12_PlaceFsrFinalBatchOverlay(const DX12FsrFinalBatchOutput& output);

// Paused frame generation without a present callback: AMD copies the game's frame to the back buffer and presents it
// inside the game's Present on `proxy`, which is about to be forwarded. A recording's copy follows at the Present too;
// one that leaves other overlays out has no place there, and then the overlay does not wait either.
DX12FsrOverlayPlacement DX12_PlaceFsrPassthroughOverlay(IDXGISwapChain* proxy);
// The game's Present on AMD's swapchain returned, whether or not an overlay was placed for it. Not for a Present that
// shows nothing (DXGI_PRESENT_TEST).
void DX12_EndFsrProxyPresent();

// The final-batch route's account of the output this thread presents now: its overlay was drawn at the Present
// (dx12_hook_ffx_topmost_batch.cpp).
void DX12_NoteNoCallbackFSRTopmostDrawnAtPresent();

// ExecuteCommandLists detour: a submission that is not CE's own, before it is forwarded. `nested`: from inside the
// forward of another submission on this thread.
void DX12_NoteFsrOutputSubmission(ID3D12CommandQueue* queue, const void* caller, bool nested);

// Present detours, inside the overlay's Present scope and before any routing: submits the overlay that waited for
// this Present.
void DX12_SettleFsrOverlayAtPresent(IDXGISwapChain* swapChain);
