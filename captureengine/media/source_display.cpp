#include "source_display.h"

#include "common/logging/logging.h"
#include "source_window.h"

#include <memory>

namespace {

bool DependsOnDisplay(PresentedColor color) {
    return color == PresentedColor::Undeclared || color == PresentedColor::UndeclaredScRgb;
}

uint64_t AnswerKey(const SourcePresentation& source) {
    return (static_cast<uint64_t>(source.source.pid) << 32) | (static_cast<uint64_t>(source.color) << 1);
}

constexpr uint64_t kHdr = 1;

}  // namespace

SourceDisplay::SourceDisplay()
    : SourceDisplay([displays = std::make_shared<ce::display_color::Displays>()](const SourcePresentation& source,
                                                                                 uint64_t nowMs) {
          const HMONITOR monitor = MonitorOfSource(source);
          return displays->ModeOf(monitor ? monitor : MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), nowMs);
      }) {}

void SourceDisplay::Watch(const SourcePresentation& source, uint64_t nowMs, bool atOnce) {
    if (!DependsOnDisplay(source.color)) {
        answer_.store(0, std::memory_order_release);
        // Listing the displays for the first time takes long enough to hold up the frames of a game that reports later.
        if (atOnce) {
            std::lock_guard<std::mutex> lock(mutex_);
            look_(source, nowMs);
        }
        return;
    }
    const bool answered = (answer_.load(std::memory_order_acquire) & ~kHdr) == AnswerKey(source);
    if (atOnce || !answered || nowMs - lookedMs_.load(std::memory_order_relaxed) >= kLookEveryMs)
        LookAgain(source, nowMs);
}

bool SourceDisplay::IsHdr(const SourcePresentation& source, uint64_t nowMs) {
    const uint64_t answer = answer_.load(std::memory_order_acquire);
    if ((answer & ~kHdr) == AnswerKey(source))
        return (answer & kHdr) != 0;
    return LookAgain(source, nowMs);
}

bool SourceDisplay::LookAgain(const SourcePresentation& source, uint64_t nowMs) {
    std::lock_guard<std::mutex> lock(mutex_);
    const ce::display_color::Mode mode = look_(source, nowMs);
    lookedMs_.store(nowMs, std::memory_order_relaxed);
    const uint64_t before = answer_.load(std::memory_order_acquire);
    if (mode == ce::display_color::Mode::kUnknown) {
        // Not remembered: the next question goes to Windows again.
        const bool hdr = (before & ~kHdr) != AnswerKey(source) || (before & kHdr) != 0;
        if (logged_ != 0) {
            logged_ = 0;
            LogWarn("[Media] Windows does not say what the game's display shows; its pixels are taken for %s (pid=%u)",
                    hdr ? "HDR" : "SDR", source.source.pid);
        }
        return hdr;
    }
    const bool hdr = mode == ce::display_color::Mode::kHdr;
    const uint64_t answer = AnswerKey(source) | (hdr ? kHdr : 0);
    answer_.store(answer, std::memory_order_release);
    if (logged_ != answer) {
        logged_ = answer;
        LogInfo("[Media] The game's display shows %s; it presents %s (pid=%u)", ce::display_color::ModeName(mode),
                PresentedColorName(source.color), source.source.pid);
    }
    return hdr;
}
