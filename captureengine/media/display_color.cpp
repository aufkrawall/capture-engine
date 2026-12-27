#include "display_color.h"

#include "common/logging/logging.h"
#include "common/platform/raii_helpers.h"

#include <algorithm>
#include <utility>

namespace ce::display_color {
namespace {

class DxgiOutputs final : public Outputs {
public:
    bool IsCurrent() override { return factory_ && factory_->IsCurrent(); }

    bool List(std::vector<DXGI_OUTPUT_DESC1>& outputs) override {
        bool complete = true;
        // A factory lists the displays as they were when it was created.
        factory_.reset();
        const HRESULT created = CreateDXGIFactory1(IID_PPV_ARGS(factory_.addressof()));
        if (FAILED(created) || !factory_) {
            LogWarn("[Display] CreateDXGIFactory1 failed while listing displays: 0x%lX",
                    static_cast<unsigned long>(created));
            return false;
        }
        for (UINT adapterIndex = 0;; ++adapterIndex) {
            ComGuard<IDXGIAdapter1> adapter;
            const HRESULT hr = factory_->EnumAdapters1(adapterIndex, adapter.addressof());
            if (hr == DXGI_ERROR_NOT_FOUND)
                return complete;
            if (FAILED(hr) || !adapter)
                return false;
            // The displays of the other adapters are described all the same.
            complete = ListOutputs(adapter.get(), outputs) && complete;
        }
    }

private:
    static bool ListOutputs(IDXGIAdapter1* adapter, std::vector<DXGI_OUTPUT_DESC1>& outputs) {
        bool complete = true;
        for (UINT outputIndex = 0;; ++outputIndex) {
            ComGuard<IDXGIOutput> output;
            const HRESULT hr = adapter->EnumOutputs(outputIndex, output.addressof());
            if (hr == DXGI_ERROR_NOT_FOUND)
                return complete;
            if (FAILED(hr) || !output)
                return false;
            ComGuard<IDXGIOutput6> output6;
            DXGI_OUTPUT_DESC1 description{};
            if (SUCCEEDED(output->QueryInterface(IID_PPV_ARGS(output6.addressof()))) && output6 &&
                SUCCEEDED(output6->GetDesc1(&description))) {
                outputs.push_back(description);
            } else {
                complete = false;
            }
        }
    }

    ComGuard<IDXGIFactory1> factory_;
};

}  // namespace

bool IsHdr(DXGI_COLOR_SPACE_TYPE outputColorSpace) {
    switch (outputColorSpace) {
        case DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020:
        case DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020:
        case DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020:
        case DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_TOPLEFT_P2020:
        case DXGI_COLOR_SPACE_YCBCR_STUDIO_GHLG_TOPLEFT_P2020:
        case DXGI_COLOR_SPACE_YCBCR_FULL_GHLG_TOPLEFT_P2020:
            return true;
        default:
            return false;
    }
}

const char* ModeName(Mode mode) {
    switch (mode) {
        case Mode::kSdr:
            return "SDR";
        case Mode::kHdr:
            return "HDR";
        case Mode::kUnknown:
        default:
            return "unknown";
    }
}

Displays::Displays() : Displays(std::make_unique<DxgiOutputs>()) {}

bool Displays::Describe(HMONITOR monitor, DXGI_OUTPUT_DESC1& description, uint64_t nowMs) {
    if (!monitor)
        return false;
    std::lock_guard<std::mutex> lock(mutex_);
    RefreshIfNeeded(nowMs);
    const auto found = std::ranges::find(current_, monitor, &DXGI_OUTPUT_DESC1::Monitor);
    if (found == current_.end())
        return false;
    description = *found;
    return true;
}

Mode Displays::ModeOf(HMONITOR monitor, uint64_t nowMs) {
    if (!monitor)
        return Mode::kUnknown;
    std::lock_guard<std::mutex> lock(mutex_);
    RefreshIfNeeded(nowMs);
    const auto found = std::ranges::find(known_, monitor, &DXGI_OUTPUT_DESC1::Monitor);
    if (found == known_.end())
        return Mode::kUnknown;
    return IsHdr(found->ColorSpace) ? Mode::kHdr : Mode::kSdr;
}

void Displays::AskAgain() {
    std::lock_guard<std::mutex> lock(mutex_);
    askAgain_ = true;
}

bool Displays::HasPendingChange(HMONITOR monitor, bool captureIsHdr) {
    if (refreshing_.load(std::memory_order_acquire))
        return true;
    std::unique_lock<std::mutex> lock(mutex_, std::try_to_lock);
    if (!lock.owns_lock() || askAgain_ || !outputs_->IsCurrent())
        return true;
    const auto found = std::ranges::find(current_, monitor, &DXGI_OUTPUT_DESC1::Monitor);
    return found == current_.end() || IsHdr(found->ColorSpace) != captureIsHdr;
}

void Displays::RefreshIfNeeded(uint64_t nowMs) {
    // A partial list can still have a valid factory that signals the next change. With no outputs at all,
    // respect the retry interval even if factory creation itself failed.
    const bool retry = !complete_ && nowMs - listedMs_ >= kRetryMs;
    const bool changed = (complete_ || !current_.empty()) && !outputs_->IsCurrent();
    if (!askAgain_ && !retry && !changed)
        return;
    refreshing_.store(true, std::memory_order_release);
    struct RefreshGuard {
        std::atomic<bool>& flag;
        ~RefreshGuard() { flag.store(false, std::memory_order_release); }
    } refreshGuard{refreshing_};
    current_.clear();
    complete_ = outputs_->List(current_);
    askAgain_ = false;
    listedMs_ = nowMs;
    if (complete_) {
        // A monitor handle that is not among them belongs to no display, and later perhaps to another one.
        known_ = current_;
        return;
    }
    // A display Windows did not describe this time keeps its last answer: a mode switch says nothing about HDR.
    for (const DXGI_OUTPUT_DESC1& output : current_) {
        const auto known = std::ranges::find(known_, output.Monitor, &DXGI_OUTPUT_DESC1::Monitor);
        if (known != known_.end())
            *known = output;
        else
            known_.push_back(output);
    }
}

}  // namespace ce::display_color
