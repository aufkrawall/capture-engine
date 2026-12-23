#pragma once

// Tells a thread that must never wait whether a window is on the current virtual desktop.
//
// Windows does not answer that itself: the call goes to the shell, another process at ordinary priority. While a game
// loads on every core the shell gets its turn late (up to 155 ms measured), and a capture thread that asked for every
// frame stood still that long. Here a thread of its own asks; the caller reads what is known so far.

#include <windows.h>
#include <atomic>
#include <cstdint>
#include <functional>
#include <thread>

namespace ce::screen_grab_privacy {

enum class DesktopAnswer : uint8_t {
    kPending,  // nothing known about this window yet
    kCurrent,
    kOther,
};

class VirtualDesktopWatch {
public:
    // Runs on the watch's own thread, with COM initialized; may take as long as it likes.
    using Question = std::function<bool(HWND)>;
    using ClockMs = uint64_t (*)();

    struct Stats {
        uint64_t answers = 0;
        uint64_t slowAnswers = 0;  // took longer than kSlowAnswerUs
        uint32_t longestUs = 0;
    };

    // An answer is asked for again at this age, so a wrong or outdated one does not last.
    static constexpr uint64_t kRefreshMs = 250;
    static constexpr uint32_t kSlowAnswerUs = 8000;

    explicit VirtualDesktopWatch(Question question = {}, ClockMs clock = nullptr);
    // Waits for a question that is being asked right now.
    ~VirtualDesktopWatch();
    VirtualDesktopWatch(const VirtualDesktopWatch&) = delete;
    VirtualDesktopWatch& operator=(const VirtualDesktopWatch&) = delete;

    // The latest answer about `window`. A different window than last time starts at kPending; a renewed question leaves
    // the previous answer standing until the new one is there. Takes no lock the asking thread could hold while it
    // has no core. Ask() and Forget() belong to one thread.
    DesktopAnswer Ask(HWND window);
    // The window was not in front in between: what was known about it no longer counts.
    void Forget();

    Stats Snapshot() const;

private:
    void Post(uint64_t nowMs);
    void Run();

    Question question_;
    ClockMs clock_;

    // The caller's side.
    HWND window_ = nullptr;
    DesktopAnswer known_ = DesktopAnswer::kPending;
    uint32_t number_ = 0;
    uint64_t askedAtMs_ = 0;

    // Between the two threads: question number in the upper half; below it the window (32 significant bits, as
    // Windows guarantees for handles shared between processes) or the DesktopAnswer.
    std::atomic<uint64_t> asked_{0};
    std::atomic<uint64_t> answered_{0};
    std::atomic<bool> stop_{false};
    HANDLE wake_ = nullptr;

    std::atomic<uint64_t> answers_{0};
    std::atomic<uint64_t> slowAnswers_{0};
    std::atomic<uint32_t> longestUs_{0};

    std::thread thread_;
};

}  // namespace ce::screen_grab_privacy
