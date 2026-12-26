#include "source_display.h"

#include "captured_hdr_game.h"
#include "common/logging/logging.h"
#include "display_color.h"

#include <memory>

namespace {

bool DependsOnDisplay(PresentedColor color) {
    return color == PresentedColor::Undeclared || color == PresentedColor::UndeclaredScRgb;
}

uint64_t AnswerKey(uint32_t pid, PresentedColor color) {
    return (static_cast<uint64_t>(pid) << 32) | (static_cast<uint64_t>(color) << 1);
}

constexpr uint64_t kHdr = 1;

}  // namespace

SourceDisplay::SourceDisplay()
    : SourceDisplay([displays = std::make_shared<ce::display_color::Displays>()](uint32_t pid, uint64_t nowMs) {
          return displays->IsHdr(MonitorOfProcess(pid), nowMs);
      }) {}

void SourceDisplay::Watch(uint32_t pid, PresentedColor color, uint64_t nowMs, bool atOnce) {
    if (!DependsOnDisplay(color)) {
        answer_.store(0, std::memory_order_release);
        // Listing the displays for the first time takes long enough to hold up the frames of a game that reports later.
        if (atOnce) {
            std::lock_guard<std::mutex> lock(mutex_);
            look_(pid, nowMs);
        }
        return;
    }
    const bool answered = (answer_.load(std::memory_order_acquire) & ~kHdr) == AnswerKey(pid, color);
    if (atOnce || !answered || nowMs - lookedMs_.load(std::memory_order_relaxed) >= kLookEveryMs)
        LookAgain(pid, color, nowMs);
}

bool SourceDisplay::IsHdr(uint32_t pid, PresentedColor color, uint64_t nowMs) {
    const uint64_t answer = answer_.load(std::memory_order_acquire);
    if ((answer & ~kHdr) == AnswerKey(pid, color))
        return (answer & kHdr) != 0;
    return LookAgain(pid, color, nowMs);
}

bool SourceDisplay::LookAgain(uint32_t pid, PresentedColor color, uint64_t nowMs) {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool hdr = look_(pid, nowMs);
    const uint64_t answer = AnswerKey(pid, color) | (hdr ? kHdr : 0);
    lookedMs_.store(nowMs, std::memory_order_relaxed);
    answer_.store(answer, std::memory_order_release);
    if (logged_ != answer) {
        logged_ = answer;
        LogInfo("[Media] The game's display shows %s; it presents %s (pid=%u)", hdr ? "HDR" : "SDR",
                PresentedColorName(color), pid);
    }
    return hdr;
}
