#include "virtual_desktop_watch.h"

#include <objbase.h>
#include <algorithm>
#include <chrono>
#include <utility>

#include "screen_grab_privacy.h"

namespace ce::screen_grab_privacy {

namespace {

uint64_t Pack(uint32_t number, uint32_t value) {
    return (static_cast<uint64_t>(number) << 32) | value;
}

uint32_t NumberOf(uint64_t packed) {
    return static_cast<uint32_t>(packed >> 32);
}

uint64_t TickCountMs() {
    return GetTickCount64();
}

}  // namespace

VirtualDesktopWatch::VirtualDesktopWatch(Question question, ClockMs clock)
    : question_(question ? std::move(question) : Question(IsWindowOnCurrentVirtualDesktop)),
      clock_(clock ? clock : TickCountMs),
      wake_(CreateEventW(nullptr, FALSE, FALSE, nullptr)) {
    // Without the event nothing is ever answered, and what depends on the answer stays black.
    if (wake_)
        thread_ = std::thread([this] { Run(); });
}

VirtualDesktopWatch::~VirtualDesktopWatch() {
    if (thread_.joinable()) {
        stop_.store(true, std::memory_order_release);
        SetEvent(wake_);
        thread_.join();
    }
    if (wake_)
        CloseHandle(wake_);
}

DesktopAnswer VirtualDesktopWatch::Ask(HWND window) {
    if (window != window_) {
        Forget();
        window_ = window;
        if (window)
            Post(clock_());
        return known_;
    }
    const uint64_t answer = answered_.load(std::memory_order_acquire);
    if (!window || NumberOf(answer) != number_)
        return known_;
    known_ = static_cast<DesktopAnswer>(answer & 0xffu);
    const uint64_t nowMs = clock_();
    if (nowMs - askedAtMs_ >= kRefreshMs)
        Post(nowMs);
    return known_;
}

void VirtualDesktopWatch::Forget() {
    window_ = nullptr;
    known_ = DesktopAnswer::kPending;
}

void VirtualDesktopWatch::Post(uint64_t nowMs) {
    askedAtMs_ = nowMs;
    ++number_;
    asked_.store(Pack(number_, static_cast<uint32_t>(HandleToULong(window_))), std::memory_order_release);
    if (wake_)
        SetEvent(wake_);
}

VirtualDesktopWatch::Stats VirtualDesktopWatch::Snapshot() const {
    return {answers_.load(std::memory_order_relaxed), slowAnswers_.load(std::memory_order_relaxed),
            longestUs_.load(std::memory_order_relaxed)};
}

void VirtualDesktopWatch::Run() {
    SetThreadDescription(GetCurrentThread(), L"CE Virtual Desktop Watch");
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    while (WaitForSingleObject(wake_, INFINITE) == WAIT_OBJECT_0 && !stop_.load(std::memory_order_acquire)) {
        const uint64_t asked = asked_.load(std::memory_order_acquire);
        // Sign-extended, not zero-extended: that is how Windows widens a 32-bit handle to 64 bits.
        const HWND window = static_cast<HWND>(LongToHandle(static_cast<LONG>(asked & 0xffffffffu)));
        const auto start = std::chrono::steady_clock::now();
        const DesktopAnswer answer = question_(window) ? DesktopAnswer::kCurrent : DesktopAnswer::kOther;
        const auto took = std::chrono::steady_clock::now() - start;
        const auto tookUs = static_cast<uint32_t>(
            std::min<int64_t>(std::chrono::duration_cast<std::chrono::microseconds>(took).count(), UINT32_MAX));
        answers_.fetch_add(1, std::memory_order_relaxed);
        if (tookUs > kSlowAnswerUs)
            slowAnswers_.fetch_add(1, std::memory_order_relaxed);
        longestUs_.store(std::max(longestUs_.load(std::memory_order_relaxed), tookUs), std::memory_order_relaxed);
        answered_.store(Pack(NumberOf(asked), static_cast<uint32_t>(answer)), std::memory_order_release);
    }
    if (SUCCEEDED(com))
        CoUninitialize();
}

}  // namespace ce::screen_grab_privacy
