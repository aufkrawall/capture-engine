#pragma once

// What Windows drives each display with: HDR or SDR, and its bit depth. Windows is asked again only after a display
// change, which DXGI reports cheaply (IDXGIFactory1::IsCurrent), so a caller can ask for every frame and learns of an
// HDR switch with the next one.

#include <windows.h>

#include <dxgi1_6.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace ce::display_color {

// Where the answers come from; the tests bring their own.
class Outputs {
public:
    virtual ~Outputs() = default;
    // False once a display changed after List, and before the first List.
    virtual bool IsCurrent() = 0;
    // Every display attached now, as far as Windows describes them. False when some are missing, as during a mode
    // switch.
    virtual bool List(std::vector<DXGI_OUTPUT_DESC1>& outputs) = 0;
};

bool IsHdr(DXGI_COLOR_SPACE_TYPE outputColorSpace);

// What a display shows. A display nobody described is not an SDR one: whoever would lose HDR by taking it for that has
// to ask.
enum class Mode { kUnknown, kSdr, kHdr };
const char* ModeName(Mode mode);

// Safe to use from several threads.
class Displays {
public:
    Displays();
    explicit Displays(std::unique_ptr<Outputs> outputs) : outputs_(std::move(outputs)) {}

    // Capture format selection requires an answer from the latest enumeration of this monitor.
    bool Describe(HMONITOR monitor, DXGI_OUTPUT_DESC1& description, uint64_t nowMs = GetTickCount64());
    // Presentation tracking keeps the last known mode during an incomplete enumeration.
    Mode ModeOf(HMONITOR monitor, uint64_t nowMs = GetTickCount64());
    // Makes the next question go to Windows, whether or not it reported a change.
    void AskAgain();
    // Callback threads cannot wait for enumeration or accept a refreshed answer that contradicts their pool.
    bool HasPendingChange(HMONITOR monitor, bool captureIsHdr);

private:
    // How soon an incomplete answer is asked for again: listing the displays takes too long for every frame.
    static constexpr uint64_t kRetryMs = 100;

    void RefreshIfNeeded(uint64_t nowMs);

    std::mutex mutex_;
    std::atomic<bool> refreshing_{false};
    std::unique_ptr<Outputs> outputs_;
    std::vector<DXGI_OUTPUT_DESC1> current_;
    std::vector<DXGI_OUTPUT_DESC1> known_;
    bool askAgain_ = true;
    bool complete_ = false;
    uint64_t listedMs_ = 0;
};

}  // namespace ce::display_color
