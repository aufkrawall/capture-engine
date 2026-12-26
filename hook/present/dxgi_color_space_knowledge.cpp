// Whether CE saw how a swapchain's colour space was established (dxgi_presentation_color.h ColorSpaceKnowledge).
// DXGI has no colour-space getter: CE knows only the SetColorSpace1 calls it intercepted. A swapchain that had
// presented before CE attached may have set HDR10 long before (session 20261212_092059, a late attach to a
// Vulkan title on NVIDIA's DXGI transport: HDR10 content saved as a washed-out SDR PNG).

#include "dxgi_shared_internal.h"
#include "presented_color_report.h"
#include "speaking_swapchain.h"

#include <atomic>

namespace DXGIShared {
namespace {
// GetLastPresentCount() + 1 at CE's first intercepted Present on the swapchain (0 is "not recorded").
// {9E4B2F07-6C31-4A58-B2D9-1F7A3C5E8D40}
constexpr GUID kCESwapChainFirstSightGuid = {
    0x9e4b2f07, 0x6c31, 0x4a58, {0xb2, 0xd9, 0x1f, 0x7a, 0x3c, 0x5e, 0x8d, 0x40}};

bool QueryFirstSightPresentCount(IDXGISwapChain* swapChain, unsigned* presentCount) {
    uint32_t stored = 0;
    UINT storedSize = sizeof(stored);
    if (!swapChain || FAILED(swapChain->GetPrivateData(kCESwapChainFirstSightGuid, &storedSize, &stored)) ||
        storedSize != sizeof(stored) || stored == 0) {
        return false;
    }
    *presentCount = stored - 1;
    return true;
}
}  // namespace

void NoteSwapChainPresentedThroughCe(IDXGISwapChain* swapChain) {
    if (!swapChain)
        return;
    // A new swapchain at a reused address skips the record: it was created while CE was attached, and "not
    // recorded" resolves to DXGI's default exactly as a zero count does. Process-wide atomic rather than
    // thread_local: capture_hook_x64.dll's per-thread TLS template is capped at 16 KiB, and almost every
    // process presents one swapchain at a time.
    static std::atomic<IDXGISwapChain*> s_lastSwapChain{nullptr};
    if (s_lastSwapChain.load(std::memory_order_acquire) == swapChain)
        return;
    unsigned recorded = 0;
    if (QueryFirstSightPresentCount(swapChain, &recorded)) {
        s_lastSwapChain.store(swapChain, std::memory_order_release);
        return;
    }
    UINT presentCount = 0;
    if (FAILED(swapChain->GetLastPresentCount(&presentCount)))
        presentCount = 0;
    const uint32_t stored = static_cast<uint32_t>(presentCount) + 1u;
    swapChain->SetPrivateData(kCESwapChainFirstSightGuid, sizeof(stored), &stored);
    s_lastSwapChain.store(swapChain, std::memory_order_release);
    DXGI_COLOR_SPACE_TYPE colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    if (presentCount != 0 && !QuerySwapChainColorSpace(swapChain, colorSpace)) {
        // One line per swapchain CE meets mid-stream: a late attach, or a swapchain created before CE's hooks.
        static std::atomic<uint32_t> s_lateSightCount{0};
        const uint32_t count = s_lateSightCount.fetch_add(1, std::memory_order_relaxed) + 1;
        if (count <= 8 || (count & (count - 1)) == 0) {
            HookLogImportant(
                "DXGI: sc=%p first intercepted after %u Presents (#%u) - CE attached after it was created, so a "
                "colour space it set before is invisible; an R10G10B10A2 chain stays HDR-unknown until it sets one "
                "again",
                static_cast<void*>(swapChain), presentCount, count);
        }
    }
}

ce::presentation_color::ColorSpaceKnowledge QuerySwapChainColorSpaceKnowledge(IDXGISwapChain* swapChain) {
    DXGI_COLOR_SPACE_TYPE colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    const bool tracked = QuerySwapChainColorSpace(swapChain, colorSpace);
    unsigned presentCount = 0;
    const bool recorded = !tracked && QueryFirstSightPresentCount(swapChain, &presentCount);
    return ce::presentation_color::ClassifyColorSpaceKnowledge(tracked, recorded, presentCount);
}

ce::presentation_color::PresentationContract ResolveSwapChainPresentationContract(IDXGISwapChain* swapChain,
                                                                                  DXGI_FORMAT format) {
    const auto encoding = ResolveSwapChainPresentationEncoding(swapChain, format);
    const bool unknown =
        ce::presentation_color::IsColorSpaceAmbiguous(format, QuerySwapChainColorSpaceKnowledge(swapChain));
    return {encoding, unknown};
}

void ReportPresentedColor(SharedMemoryLayout* sharedMemory, IDXGISwapChain* swapChain,
                          const DXGI_SWAP_CHAIN_DESC& desc) {
    static ce::SpeakingSwapchain s_speaker;
    if (!sharedMemory || !swapChain ||
        !s_speaker.Speaks(reinterpret_cast<uintptr_t>(swapChain),
                          static_cast<uint64_t>(desc.BufferDesc.Width) * desc.BufferDesc.Height)) {
        return;
    }
    const DXGI_FORMAT format = desc.BufferDesc.Format;
    const uint32_t pid = GetCurrentProcessId();
    const PresentedColor color =
        ce::presentation_color::ReportedColor(ResolveSwapChainPresentationContract(swapChain, format));
    const PresentedColor before = sharedMemory->PresentedColors().Of(pid);
    if (color == before)
        return;
    const bool taken = sharedMemory->PresentedColors().Report(pid, color);
    static ce::log_meter::ChangeGate s_gate;
    if (const auto verdict = s_gate.Observe(ce::log_meter::FieldKey(swapChain, format, color, before, taken))) {
        HookLogImportant("DXGI: Presented color %s reported (was %s, sc=%p format=%d taken=%d)%s",
                         PresentedColorName(color), PresentedColorName(before), static_cast<void*>(swapChain),
                         static_cast<int>(format), taken ? 1 : 0,
                         ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
    }
}

}  // namespace DXGIShared
