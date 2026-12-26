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
// What CE knew of the swapchain when it first met it: at its creation when CE wraps it, else at the first Present CE
// intercepts.
struct FirstSight {
    uint32_t presentCount = 0;
    uint32_t watched = 0;  // CE saw SetColorSpace1 calls on it from then on
};
// {9E4B2F07-6C31-4A58-B2D9-1F7A3C5E8D40}
constexpr GUID kCESwapChainFirstSightGuid = {
    0x9e4b2f07, 0x6c31, 0x4a58, {0xb2, 0xd9, 0x1f, 0x7a, 0x3c, 0x5e, 0x8d, 0x40}};

bool QueryFirstSight(IDXGISwapChain* swapChain, FirstSight* sight) {
    UINT storedSize = sizeof(*sight);
    return SUCCEEDED(swapChain->GetPrivateData(kCESwapChainFirstSightGuid, &storedSize, sight)) &&
           storedSize == sizeof(*sight);
}

FirstSight RecordFirstSight(IDXGISwapChain* swapChain, bool watched) {
    UINT presentCount = 0;
    if (FAILED(swapChain->GetLastPresentCount(&presentCount)))
        presentCount = 0;
    const FirstSight sight{presentCount, watched ? 1u : 0u};
    swapChain->SetPrivateData(kCESwapChainFirstSightGuid, sizeof(sight), &sight);
    return sight;
}

// The number of the Present this swapchain is in or preparing: all sites of one Present see the same count, the next one
// a higher one. A swapchain that does not count cannot be told to repeat itself, so each call is a Present then.
uint64_t PresentOf(IDXGISwapChain* swapChain) {
    UINT presentCount = 0;
    if (SUCCEEDED(swapChain->GetLastPresentCount(&presentCount)))
        return presentCount;
    static std::atomic<uint64_t> s_uncounted{uint64_t{1} << 32};
    return s_uncounted.fetch_add(1, std::memory_order_relaxed);
}
}  // namespace

void NoteSwapChainPresentedThroughCe(IDXGISwapChain* swapChain) {
    // Asked of the swapchain every time: a remembered address would take a new swapchain that got it for the old one,
    // also one the game created while CaptureEngine was closed.
    FirstSight sight;
    if (!swapChain || QueryFirstSight(swapChain, &sight))
        return;
    sight = RecordFirstSight(swapChain, dxgi_shared_oSetColorSpace1Trampoline.load(std::memory_order_acquire) ||
                                            IsWrappedSwapChainObject(swapChain));
    DXGI_COLOR_SPACE_TYPE colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    if ((sight.presentCount != 0 || sight.watched == 0) && !QuerySwapChainColorSpace(swapChain, colorSpace)) {
        // One line per swapchain CE meets mid-stream: a late attach, a swapchain created before CE's hooks or while
        // CaptureEngine was closed, or no SetColorSpace1 hook.
        static std::atomic<uint32_t> s_lateSightCount{0};
        const uint32_t count = s_lateSightCount.fetch_add(1, std::memory_order_relaxed) + 1;
        if (count <= 8 || (count & (count - 1)) == 0) {
            HookLogImportant(
                "DXGI: sc=%p first intercepted after %u Presents (colorSpaceWatched=%u #%u) - a colour space it set "
                "before is invisible; an R10G10B10A2 chain stays HDR-unknown until it sets one again",
                static_cast<void*>(swapChain), sight.presentCount, sight.watched, count);
        }
    }
}

void NoteSwapChainWrapped(IDXGISwapChain* swapChain) {
    FirstSight sight;
    if (swapChain && !QueryFirstSight(swapChain, &sight))
        RecordFirstSight(swapChain, /*watched=*/true);
}

ce::presentation_color::ColorSpaceKnowledge QuerySwapChainColorSpaceKnowledge(IDXGISwapChain* swapChain) {
    DXGI_COLOR_SPACE_TYPE colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    const bool tracked = QuerySwapChainColorSpace(swapChain, colorSpace);
    FirstSight sight;
    const bool recorded = !tracked && swapChain && QueryFirstSight(swapChain, &sight);
    return ce::presentation_color::ClassifyColorSpaceKnowledge(tracked, recorded, sight.presentCount,
                                                               sight.watched != 0);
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
                          static_cast<uint64_t>(desc.BufferDesc.Width) * desc.BufferDesc.Height,
                          [swapChain] { return PresentOf(swapChain); })) {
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
