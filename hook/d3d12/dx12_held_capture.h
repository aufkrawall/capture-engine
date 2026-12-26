#pragma once

// Capture publication on D3D12 and the clean copies held before a third-party overlay drew: for CE's own overlay pass
// (capture_ / screenshot_include_overlay) and for a Present site's final-output capture. Included by
// dx12_hook_internal.h, whose types these declarations use.

// kHoldForOwnOverlay: the copy is withheld from the recording until DX12_ReleaseHeldCapture, so CE's own overlay
// can be drawn onto it first (a clean pre-third-party copy precedes CE's overlay pass; dx12_pre_third_party_capture).
// kHoldForPresentSite: a clean copy taken before a third-party overlay drew on a route whose Present site captures
// the final output with timing of its own (Streamline / DLSS frame generation). That site's capture adopts it -
// published with its metadata instead of copying the back buffer - or it is discarded when the site records nothing.
// ...AndOwnOverlay: CE's overlay pass draws onto it as well before that capture (capture_include_overlay).
enum class DX12CaptureHandoff : uint8_t {
    kPublish,
    kHoldForOwnOverlay,
    kHoldForPresentSite,
    kHoldForPresentSiteAndOwnOverlay,
};
bool PublishDX12CapturedFrame(IDXGISwapChain* pSwapChain, SharedMemoryLayout* shm,
                             ID3D12CommandQueue* captureQueue, bool hasCurrentBackBufferIdx,
                             UINT currentBackBufferIdx, const FrameCaptureMetadata* metadata = nullptr,
                             ExecuteCommandListsPtr executeCommandLists = nullptr, bool embeddedCopy = false,
                             DX12CaptureHandoff handoff = DX12CaptureHandoff::kPublish,
                             SharedCaptureD3D12::PaintCopyPtr paintCopy = nullptr);
// A held copy as a render target for a command list submitted to `queue` next, for `swapChain`'s overlay pass: the
// copy's own queue and chain only, so the draw is ordered after the copy. Valid until DX12_ReleaseHeldCapture.
struct DX12HeldCaptureTarget {
    ID3D12Resource* texture = nullptr;  // COMMON between submissions (simultaneous-access texture)
    D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
};
// Every held copy - the recording's and a screenshot's - the overlay pass of `queue`/`swapChain` draws onto; the
// number written to `targets`.
uint32_t DX12_HeldCaptureOverlayTargets(ID3D12CommandQueue* queue, IDXGISwapChain* swapChain,
                                        DX12HeldCaptureTarget* targets, uint32_t capacity);
// CE's overlay was recorded onto the held copies, in a list submitted to their queue before the release.
void DX12_NoteHeldCaptureOverlayRecorded();
// Renders `adapter`'s overlay with `list` - onto the held copies of `queue`/`swapChain` as well. True when any held
// copy got the draws; the caller notes that once the list reached `queue` (DX12_NoteHeldCaptureOverlayRecorded).
bool DX12_RenderOverlayOntoHeldCopies(OverlayAdapter& adapter, ID3D12GraphicsCommandList* list,
                                      ID3D12CommandQueue* queue, IDXGISwapChain* swapChain, int width, int height,
                                      GraphOutputContext graphOutput = {});
// Hands the held copies over - the recording's to the ring, a screenshot's to its readback - after the list that
// drew CE's overlay onto them was submitted, or as copied, naming why CE's overlay is missing. A no-op when nothing
// is held.
// kAfterOverlayList keeps a copy held for the Present site's capture (kHoldForPresentSite); kPresentExit discards one
// that site never adopted.
enum class DX12HeldCaptureMoment : uint8_t { kAfterOverlayList, kPresentExit };
void DX12_ReleaseHeldCapture(DX12HeldCaptureMoment moment, const char* reasonWithoutOverlay);

// A screenshot taken before a third-party overlay drew, held for CE's own overlay (dx12_held_screenshot.cpp): the
// back buffer is copied on `queue` now and read back after this Present's overlay list. True claims the request: it
// is no longer pending, and no other route serves it. False leaves it to the caller's own screenshot, unless it was
// completed as refused.
bool DX12_HoldScreenshotForOwnOverlay(IDXGISwapChain* swapChain, SharedMemoryLayout* shm, uint64_t requestId,
                                      ID3D12CommandQueue* queue, ExecuteCommandListsPtr executeCommandLists);
bool DX12_HeldScreenshotOverlayTarget(ID3D12CommandQueue* queue, IDXGISwapChain* swapChain,
                                      DX12HeldCaptureTarget* target);
void DX12_NoteHeldScreenshotOverlayRecorded();
// The end of this thread's Present, or of its overlay pass; another thread's held screenshot stays held.
void DX12_ReleaseHeldScreenshot(const char* reasonWithoutOverlay);

// An output copied inside a frame generation runtime's own composition batch (no-callback FSR) is composed before
// the runtime's pacing wait for its Present - a generated output right after the real one before it. Its ring entry
// therefore waits for the next Present on the composing thread, the one that shows it, and carries that Present's
// time; stamped at composition, a generated output took the time of the real one before it (FlowThirdPartyCaptureFG.
// FSRWithoutAPresentCallback*: every pair shared one timestamp).
void DX12_PublishCaptureAtPresent();
