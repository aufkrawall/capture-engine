#include "source_display.h"

#include "common/logging/logging.h"
#include "source_window.h"

#include <memory>

namespace {

bool DependsOnDisplay(PresentedColor color) {
    return color == PresentedColor::Undeclared || color == PresentedColor::UndeclaredScRgb;
}

constexpr uint64_t kHdr = 2;
constexpr uint64_t kForceRefreshMs = 2000;

// Handles have 32 significant bits.
uint64_t AnswerKey(HMONITOR monitor) {
    return (static_cast<uint64_t>(HandleToULong(monitor)) << 32) | 1;
}

}  // namespace

SourceDisplay::SourceDisplay()
    : SourceDisplay([] {
          auto displays = std::make_shared<ce::display_color::Displays>();
          return Desktop{
              [](const SourcePresentation& source) {
                  const HMONITOR monitor = MonitorOfSource(source);
                  return monitor ? monitor : MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
              },
              [displays](HMONITOR monitor, uint64_t nowMs) { return displays->ModeOf(monitor, nowMs); },
              [displays]() { displays->AskAgain(); },
          };
      }()) {}

void SourceDisplay::Watch(const SourcePresentation& source, uint64_t nowMs, bool atOnce) {
    const uint64_t lastForced = forcedRefreshMs_.load(std::memory_order_relaxed);
    const bool forceRefresh = atOnce || lastForced == 0 || nowMs - lastForced >= kForceRefreshMs;
    if (!DependsOnDisplay(source.color)) {
        answer_.store(0, std::memory_order_release);
        // Listing the displays for the first time takes long enough to hold up the frames of a game that reports later.
        if (atOnce) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (desktop_.askAgain)
                desktop_.askAgain();
            forcedRefreshMs_.store(nowMs, std::memory_order_relaxed);
            desktop_.modeOf(desktop_.monitorOf(source), nowMs);
        }
        return;
    }
    const HMONITOR monitor = desktop_.monitorOf(source);
    const bool answered = (answer_.load(std::memory_order_acquire) & ~kHdr) == AnswerKey(monitor);
    if (forceRefresh || !answered || nowMs - lookedMs_.load(std::memory_order_relaxed) >= kLookEveryMs)
        LookAgain(source, monitor, nowMs, forceRefresh);
}

bool SourceDisplay::IsHdr(const SourcePresentation& source, uint64_t nowMs, HMONITOR presentedOn) {
    const uint64_t answer = answer_.load(std::memory_order_acquire);
    if (presentedOn && (answer & ~kHdr) == AnswerKey(presentedOn))
        return (answer & kHdr) != 0;
    const HMONITOR monitor = desktop_.monitorOf(source);
    if (presentedOn && presentedOn != monitor) {
        // The answer the loop keeps is that of the window's display now, so this one is not remembered.
        std::lock_guard<std::mutex> lock(mutex_);
        const ce::display_color::Mode mode = desktop_.modeOf(presentedOn, nowMs);
        if (mode != ce::display_color::Mode::kUnknown)
            return mode == ce::display_color::Mode::kHdr;
    }
    if ((answer & ~kHdr) == AnswerKey(monitor))
        return (answer & kHdr) != 0;
    return LookAgain(source, monitor, nowMs, false);
}

bool SourceDisplay::LookAgain(const SourcePresentation& source, HMONITOR monitor, uint64_t nowMs, bool forceRefresh) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (forceRefresh) {
        if (desktop_.askAgain)
            desktop_.askAgain();
        forcedRefreshMs_.store(nowMs, std::memory_order_relaxed);
    }
    const ce::display_color::Mode mode = desktop_.modeOf(monitor, nowMs);
    lookedMs_.store(nowMs, std::memory_order_relaxed);
    const uint64_t before = answer_.load(std::memory_order_acquire);
    if (mode == ce::display_color::Mode::kUnknown) {
        // Not remembered: the next question goes to Windows again.
        const bool hdr = (before & ~kHdr) != AnswerKey(monitor) || (before & kHdr) != 0;
        if (logged_ != 0) {
            logged_ = 0;
            LogWarn("[Media] Windows does not say what the game's display shows; its pixels are taken for %s (pid=%u)",
                    hdr ? "HDR" : "SDR", source.source.pid);
        }
        return hdr;
    }
    const bool hdr = mode == ce::display_color::Mode::kHdr;
    const uint64_t answer = AnswerKey(monitor) | (hdr ? kHdr : 0);
    answer_.store(answer, std::memory_order_release);
    if (logged_ != answer) {
        logged_ = answer;
        LogInfo("[Media] The game's display shows %s; it presents %s (pid=%u hmon=0x%p)",
                ce::display_color::ModeName(mode), PresentedColorName(source.color), source.source.pid, monitor);
    }
    return hdr;
}
