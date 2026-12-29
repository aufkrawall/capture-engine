// Whether CE saw how a swapchain's colour space was established (dxgi_presentation_color.h ColorSpaceKnowledge).
// DXGI has no colour-space getter: CE knows only the SetColorSpace1 calls it intercepted. A swapchain that had
// presented before CE attached may have set HDR10 long before (session 20261212_092059, a late attach to a
// Vulkan title on NVIDIA's DXGI transport: HDR10 content saved as a washed-out SDR PNG).

#include "dxgi_shared_internal.h"
#include "dxgi_present_color_scope.h"
#include "presented_color_report.h"
#include "speaking_swapchain.h"

#include <atomic>
#include <memory>

namespace DXGIShared {
namespace {
// What CE knew of the swapchain when it first met it.
struct FirstSight {
    uint32_t presentCount = 0;          // UINT32_MAX: it does not count
    uint32_t watchedSinceCreation = 0;  // CE saw its creation and every SetColorSpace1 call on it since
};
// {9E4B2F07-6C31-4A58-B2D9-1F7A3C5E8D40}
constexpr GUID kCESwapChainFirstSightGuid = {
    0x9e4b2f07, 0x6c31, 0x4a58, {0xb2, 0xd9, 0x1f, 0x7a, 0x3c, 0x5e, 0x8d, 0x40}};
// {4A1D72C8-9B3E-46F1-A82D-5C0E7F1B39A2}
constexpr GUID kCESwapChainSpeakerLifetimeGuid = {
    0x4a1d72c8, 0x9b3e, 0x46f1, {0xa8, 0x2d, 0x5c, 0x0e, 0x7f, 0x1b, 0x39, 0xa2}};

bool QueryFirstSight(IDXGISwapChain* swapChain, FirstSight* sight) {
    UINT storedSize = sizeof(*sight);
    return SUCCEEDED(swapChain->GetPrivateData(kCESwapChainFirstSightGuid, &storedSize, sight)) &&
           storedSize == sizeof(*sight);
}

void RecordFirstSight(IDXGISwapChain* swapChain, const FirstSight& sight) {
    swapChain->SetPrivateData(kCESwapChainFirstSightGuid, sizeof(sight), &sight);
}

// The number of the Present this swapchain is in or preparing: all sites of one Present see the same count, the next one
// a higher one. When DXGI does not count, share the enclosing Present's fallback id across all sites of that Present.
uint64_t PresentOf(IDXGISwapChain* swapChain) {
    UINT presentCount = 0;
    if (SUCCEEDED(swapChain->GetLastPresentCount(&presentCount)))
        return presentCount;
    if (const uint64_t scopeId = PresentColorScope::CurrentFallbackPresentId(swapChain); scopeId != 0)
        return scopeId;
    static std::atomic<uint64_t> s_uncounted{uint64_t{1} << 32};
    return s_uncounted.fetch_add(1, std::memory_order_relaxed);
}

bool DxgiWindowVisible(uintptr_t hwnd) {
    return IsWindowVisible(reinterpret_cast<HWND>(hwnd)) != FALSE;
}

const std::shared_ptr<ce::SpeakingSwapchain>& DxgiSpeakingSwapchainShared() {
    static const auto s_speaker = std::make_shared<ce::SpeakingSwapchain>();
    return s_speaker;
}

ce::SpeakingSwapchain& DxgiSpeakingSwapchain() {
    return *DxgiSpeakingSwapchainShared();
}

void EndSpeakingSwapchainKey(ce::SpeakingSwapchain& speaker, uint64_t swapchainKey,
                             SharedMemoryLayout* fallbackMemory = nullptr) {
    speaker.Ended(swapchainKey, [fallbackMemory] {
        if (HookIsShuttingDown())
            return;
        SharedMemoryLayout* const memory = fallbackMemory ? fallbackMemory : GetHookSharedMemory();
        if (memory)
            memory->PresentedColors().Withdraw(GetCurrentProcessId(), PresentedColorObserver::kDxgi);
    });
}

// Attached to the speaking swapchain via DXGI SetPrivateDataInterface so even unwrapped swapchains release ownership
// at exact COM destruction time without keeping a raw pointer or a timer.
class SwapChainSpeakerLifetimeSentinel final : public IUnknown {
public:
    SwapChainSpeakerLifetimeSentinel(uint64_t swapchainKey, std::weak_ptr<ce::SpeakingSwapchain> speaker)
        : swapchainKey_(swapchainKey), speaker_(std::move(speaker)) {}

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (!out)
            return E_POINTER;
        if (riid == __uuidof(IUnknown)) {
            *out = static_cast<IUnknown*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(refs_.fetch_add(1, std::memory_order_relaxed) + 1);
    }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG remaining = static_cast<ULONG>(refs_.fetch_sub(1, std::memory_order_acq_rel) - 1);
        if (remaining == 0) {
            if (armed_.load(std::memory_order_acquire)) {
                if (const auto speaker = speaker_.lock())
                    EndSpeakingSwapchainKey(*speaker, swapchainKey_);
            }
            delete this;
        }
        return remaining;
    }

    void Arm() { armed_.store(true, std::memory_order_release); }

private:
    const uint64_t swapchainKey_;
    std::weak_ptr<ce::SpeakingSwapchain> speaker_;
    std::atomic<bool> armed_{false};
    std::atomic<ULONG> refs_{1};
};

void AttachSpeakerLifetimeSentinel(IDXGISwapChain* swapChain, uint64_t swapchainKey) {
    if (!swapChain)
        return;
    IUnknown* existing = nullptr;
    UINT size = sizeof(IUnknown*);
    if (SUCCEEDED(swapChain->GetPrivateData(kCESwapChainSpeakerLifetimeGuid, &size, static_cast<void*>(&existing))) &&
        existing) {
        existing->Release();
        return;
    }
    auto* sentinel = new (std::nothrow) SwapChainSpeakerLifetimeSentinel(swapchainKey, DxgiSpeakingSwapchainShared());
    if (!sentinel)
        return;
    const HRESULT hr = swapChain->SetPrivateDataInterface(kCESwapChainSpeakerLifetimeGuid, sentinel);
    if (SUCCEEDED(hr)) {
        sentinel->Arm();
    } else {
        // Registration failed: keep ownership of the live swapchain instead of letting the local Release() end it.
        static std::atomic<uint32_t> s_failLogs{0};
        if (s_failLogs.fetch_add(1, std::memory_order_relaxed) < 8) {
            HookLogImportant("DXGI: Failed to register speaking-swapchain lifetime sentinel hr=0x%08lX sc=%p",
                             static_cast<unsigned long>(hr), static_cast<void*>(swapChain));
        }
    }
    sentinel->Release();
}
bool IsSwapChainSetColorSpace1Watched(IDXGISwapChain* swapChain) {
    if (!swapChain)
        return false;
    if (IsWrappedSwapChainObject(swapChain))
        return true;
    if (!dxgi_shared_oSetColorSpace1Trampoline.load(std::memory_order_acquire))
        return false;
    void* const hookedTarget = dxgi_shared_oSetColorSpace1Target.load(std::memory_order_acquire);
    if (!hookedTarget)
        return false;
    void* const method = ReadSwapChainSetColorSpace1Method(swapChain);
    return method && (method == hookedTarget || method == reinterpret_cast<void*>(DetourSetColorSpace1));
}
}  // namespace

void ClearSwapChainFirstSightCertainty(IDXGISwapChain* swapChain) {
    if (!swapChain)
        return;
    // Remove first: DXGI frees private data even when allocating a replacement fails (e.g. E_OUTOFMEMORY).
    if (SUCCEEDED(swapChain->SetPrivateData(kCESwapChainFirstSightGuid, 0, nullptr)))
        return;
    FirstSight sight;
    if (QueryFirstSight(swapChain, &sight)) {
        sight.watchedSinceCreation = 0;
        RecordFirstSight(swapChain, sight);
    } else {
        RecordFirstSight(swapChain, FirstSight{UINT32_MAX, 0});
    }
}

void NoteSwapChainCreated(HRESULT hr, IUnknown* created) {
    IDXGISwapChain* swapChain = nullptr;
    if (FAILED(hr) || !created || FAILED(created->QueryInterface(IID_PPV_ARGS(&swapChain))) || !swapChain)
        return;
    // Several creation hooks can sit in one chain of calls; the innermost one is the first to see it.
    FirstSight sight;
    if (!QueryFirstSight(swapChain, &sight)) {
        sight.watchedSinceCreation = IsSwapChainSetColorSpace1Watched(swapChain) ? 1u : 0u;
        RecordFirstSight(swapChain, sight);
    }
    swapChain->Release();
}

void NoteSwapChainWrapped(IDXGISwapChain* swapChain) {
    // The wrapper sees every later call, also where no hook does. Swapchains are wrapped where they are created; one
    // that has presented already was not.
    FirstSight sight;
    if (!swapChain || (QueryFirstSight(swapChain, &sight) && (sight.watchedSinceCreation || sight.presentCount != 0)))
        return;
    UINT presentCount = 0;
    if (SUCCEEDED(swapChain->GetLastPresentCount(&presentCount)) && presentCount == 0)
        RecordFirstSight(swapChain, FirstSight{0, 1});
}

void NoteSwapChainPresentedThroughCe(IDXGISwapChain* swapChain) {
    // Asked of the swapchain every time: a remembered address would take a new swapchain that got it for the old one,
    // also one the game created while CaptureEngine was closed.
    FirstSight sight;
    if (!swapChain || QueryFirstSight(swapChain, &sight))
        return;
    UINT presentCount = 0;
    sight.presentCount = SUCCEEDED(swapChain->GetLastPresentCount(&presentCount)) ? presentCount : UINT32_MAX;
    RecordFirstSight(swapChain, sight);
    DXGI_COLOR_SPACE_TYPE colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    if (!QuerySwapChainColorSpace(swapChain, colorSpace)) {
        // One line per swapchain CE meets mid-stream: a late attach, or one created before CE's hooks or while
        // CaptureEngine was closed.
        static std::atomic<uint32_t> s_lateSightCount{0};
        const uint32_t count = s_lateSightCount.fetch_add(1, std::memory_order_relaxed) + 1;
        if (count <= 8 || (count & (count - 1)) == 0) {
            HookLogImportant(
                "DXGI: sc=%p first met after %d Presents (#%u) - a colour space it set before is invisible; an "
                "R10G10B10A2 chain stays HDR-unknown until it sets one again",
                static_cast<void*>(swapChain), static_cast<int>(sight.presentCount), count);
        }
    }
}

ce::presentation_color::ColorSpaceKnowledge QuerySwapChainColorSpaceKnowledge(IDXGISwapChain* swapChain) {
    DXGI_COLOR_SPACE_TYPE colorSpace = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    const bool tracked = QuerySwapChainColorSpace(swapChain, colorSpace);
    FirstSight sight;
    return ce::presentation_color::ClassifyColorSpaceKnowledge(
        tracked, !tracked && swapChain && QueryFirstSight(swapChain, &sight) && sight.watchedSinceCreation != 0);
}

ce::presentation_color::PresentationContract ResolveSwapChainPresentationContract(IDXGISwapChain* swapChain,
                                                                                  DXGI_FORMAT format) {
    const auto encoding = ResolveSwapChainPresentationEncoding(swapChain, format);
    const bool unknown =
        ce::presentation_color::IsColorSpaceAmbiguous(format, QuerySwapChainColorSpaceKnowledge(swapChain));
    return {encoding, unknown};
}

FrameColorStamp FrameColorOf(const SharedMemoryLayout& sharedMemory, IDXGISwapChain* swapChain, DXGI_FORMAT format) {
    DXGI_SWAP_CHAIN_DESC desc{};
    const bool haveDesc = swapChain && SUCCEEDED(swapChain->GetDesc(&desc));
    const HWND window = haveDesc ? desc.OutputWindow : nullptr;
    const uint64_t pixels = haveDesc ? static_cast<uint64_t>(desc.BufferDesc.Width) * desc.BufferDesc.Height : 0;
    return ce::presentation_color::StampFrameColor(
        sharedMemory, ce::presentation_color::ReportedColor(ResolveSwapChainPresentationContract(swapChain, format)),
        PresentedColorObserver::kDxgi, window, pixels);
}

static void PublishPicture(SharedMemoryLayout* sharedMemory, IDXGISwapChain* swapChain,
                           const PresentedSwapchain& picture, DXGI_FORMAT format) {
    const uint32_t pid = GetCurrentProcessId();
    PresentedColorReports& reports = sharedMemory->PresentedColors();
    const PresentedColor color = picture.color;
    const PresentedColor before = reports.Of(pid, PresentedColorObserver::kDxgi).color;
    bool taken = false;
    const bool speaks = DxgiSpeakingSwapchain().PublishIfSpeaking(
        reinterpret_cast<uintptr_t>(swapChain),
        [&] { taken = reports.Report(pid, picture, PresentedColorObserver::kDxgi); });
    if (!speaks || color == before)
        return;
    static ce::log_meter::ChangeGate s_gate;
    if (const auto verdict = s_gate.Observe(ce::log_meter::FieldKey(swapChain, format, color, before, taken))) {
        HookLogImportant("DXGI: Presented color %s reported (was %s, sc=%p format=%d window=%p taken=%d)%s",
                         PresentedColorName(color), PresentedColorName(before), static_cast<void*>(swapChain),
                         static_cast<int>(format), ULongToHandle(picture.window), taken ? 1 : 0,
                         ce::log_meter::SuppressedNote(verdict.suppressed).c_str());
    }
}

void NoteSwapChainEnded(IDXGISwapChain* swapChain) {
    if (!swapChain)
        return;
    EndSpeakingSwapchainKey(DxgiSpeakingSwapchain(), reinterpret_cast<uintptr_t>(swapChain));
}

void PresentColorScope::Finish(HRESULT result, SharedMemoryLayout* live) {
    auto* current = CurrentColors();
    if (!current || !current->mapping_)
        return;
    const bool publish = result == S_OK && current->mapping_ == live;
    current->mapping_ = nullptr;
    if (!publish)
        return;
    const uint64_t swapchainKey = reinterpret_cast<uintptr_t>(current->chain_);
    bool becameSpeaker = false;
    const bool committed = DxgiSpeakingSwapchain().CommitPresent(
        swapchainKey, current->picture_.pixels, current->present_,
        reinterpret_cast<uintptr_t>(ULongToHandle(current->picture_.window)), DxgiWindowVisible, &becameSpeaker);
    if (becameSpeaker)
        AttachSpeakerLifetimeSentinel(current->chain_, swapchainKey);
    if (committed && current->publishColor_)
        PublishPicture(live, current->chain_, current->picture_, current->format_);
}

bool ReportPresentedColor(SharedMemoryLayout* sharedMemory, IDXGISwapChain* swapChain,
                          const DXGI_SWAP_CHAIN_DESC& desc) {
    if (!sharedMemory || !swapChain)
        return false;
    const uint64_t swapchainKey = reinterpret_cast<uintptr_t>(swapChain);
    const uint64_t pixels = static_cast<uint64_t>(desc.BufferDesc.Width) * desc.BufferDesc.Height;
    const uintptr_t window = reinterpret_cast<uintptr_t>(desc.OutputWindow);
    uint64_t present = 0;
    const bool maySpeak = DxgiSpeakingSwapchain().MayPresent(
        swapchainKey, pixels, [swapChain] { return PresentOf(swapChain); }, present, window, DxgiWindowVisible);
    const DXGI_FORMAT format = desc.BufferDesc.Format;
    const PresentedColor color =
        maySpeak ? ce::presentation_color::ReportedColor(ResolveSwapChainPresentationContract(swapChain, format))
                 : PresentedColor::NotReported;
    const PresentedSwapchain picture{color, HandleToULong(desc.OutputWindow), pixels};
    // Independent FG callbacks can name a different output with no corresponding result here.
    if (PresentColorScope::Defer(sharedMemory, swapChain, picture, format, present, maySpeak))
        return maySpeak;
    bool becameSpeaker = false;
    const bool committed = DxgiSpeakingSwapchain().CommitPresent(swapchainKey, pixels, present, window,
                                                                 DxgiWindowVisible, &becameSpeaker);
    if (becameSpeaker)
        AttachSpeakerLifetimeSentinel(swapChain, swapchainKey);
    if (committed && maySpeak)
        PublishPicture(sharedMemory, swapChain, picture, format);
    return committed && maySpeak;
}

}  // namespace DXGIShared
