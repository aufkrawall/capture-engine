#include "gpu_turn_monitor.h"

#include <algorithm>

namespace ce::media {
namespace {

// The encoder thread was woken by the end of the conversion, not a moment after it.
constexpr uint64_t kWaitedUs = 200;
// What one turn finishes is seen within this time.
constexpr uint64_t kSameTurnUs = 3000;
constexpr size_t kMinConversions = 30;
// Of all conversions. An encoder thread that is busy with its own work for most of the time finds most of them finished;
// one that never keeps up knows nothing, and then the scheduler is not what is slow.
constexpr double kMinKnownPart = 0.25;
constexpr size_t kMinNewFrames = 20;
// Beside a load that fills the GPU a conversion waited for 0.14 of a frame in the good state, at 30 and at 15 fps, and
// for half a frame and more in the bad one.
constexpr double kLongWaitFrames = 0.30;
// Every new frame has its turn in the bad state; a second one now and then is the desktop's or the encoder's. A busy
// encoder thread may see two of them as one.
constexpr double kMinConversionsPerFrame = 1.5;
constexpr double kMinTurnsPerFrame = 0.5;
constexpr double kMaxTurnsPerFrame = 1.25;

}  // namespace

std::optional<GpuTurnMonitor::Window> GpuTurnMonitor::Observe(const Conversion& conversion) {
    std::optional<Window> closed;
    if (windowStartUs_ == 0) {
        windowStartUs_ = conversion.handedOverUs;
    } else if (conversion.handedOverUs >= windowStartUs_ + kWindowUs) {
        closed = Judge();
        Take(*closed);
        windowStartUs_ = conversion.handedOverUs;
        newFrames_ = 0;
        turns_ = 0;
        waits_.clear();
    }

    lastHandOverUs_ = conversion.handedOverUs;
    newFrames_ += conversion.newFrame ? 1 : 0;
    const auto since = [&](uint64_t us) { return us > conversion.handedOverUs ? us - conversion.handedOverUs : 0; };
    const bool exact = conversion.waitedUs >= kWaitedUs;
    if (exact)
        finishedByUs_ = conversion.finishedUs;
    waits_.push_back({since(finishedByUs_), since(conversion.finishedUs)});
    // What was handed over after the last turn needed one more, and so did what ended clearly after it.
    if (conversion.handedOverUs > lastTurnUs_ || (exact && conversion.finishedUs > lastTurnUs_ + kSameTurnUs)) {
        ++turns_;
        lastTurnUs_ = std::max(lastTurnUs_, conversion.finishedUs);
    }
    return closed;
}

void GpuTurnMonitor::Take(const Window& window) {
    ++totals_.windows;
    if (!window.judged) {
        against_ = 0;  // two bad moments with minutes of not knowing between them are no lasting state
        return;
    }
    const double waitFrames = window.waitMs / window.frameMs;
    totals_.lowestWaitFrames = totals_.judged == 0 ? waitFrames : std::min(totals_.lowestWaitFrames, waitFrames);
    totals_.highestWaitFrames = std::max(totals_.highestWaitFrames, waitFrames);
    ++totals_.judged;
    totals_.oneTurn += window.oneTurn ? 1 : 0;
    against_ = window.oneTurn != oneTurn_ ? against_ + 1 : 0;
    if (against_ >= kWindowsToChange) {
        oneTurn_ = window.oneTurn;
        against_ = 0;
    }
}

GpuTurnMonitor::Window GpuTurnMonitor::Judge() const {
    Window window;
    window.conversions = waits_.size();
    if (newFrames_ == 0 || lastHandOverUs_ <= windowStartUs_)  // no length to measure a frame by
        return window;
    // Not the length of the window: a pause at its end is no slow game.
    const double frameUs = static_cast<double>(lastHandOverUs_ - windowStartUs_) / static_cast<double>(newFrames_);
    window.frameMs = frameUs / 1000.0;
    window.turnsPerFrame = static_cast<double>(turns_) / static_cast<double>(newFrames_);
    // A range says something only where all of it is long or all of it is short.
    const double longUs = kLongWaitFrames * frameUs;
    std::vector<uint64_t> known;
    size_t longWaits = 0;
    for (const Wait& wait : waits_) {
        if (static_cast<double>(wait.atLeastUs) >= longUs) {
            known.push_back(wait.atLeastUs);
            ++longWaits;
        } else if (static_cast<double>(wait.atMostUs) < longUs) {
            known.push_back(wait.atMostUs);
        }
    }
    if (known.empty())
        return window;
    const auto middle = known.begin() + static_cast<std::ptrdiff_t>(known.size() / 2);
    std::nth_element(known.begin(), middle, known.end());
    window.waitMs = static_cast<double>(*middle) / 1000.0;
    window.judged = known.size() >= kMinConversions && newFrames_ >= kMinNewFrames &&
                    static_cast<double>(known.size()) >= kMinKnownPart * static_cast<double>(waits_.size()) &&
                    static_cast<double>(waits_.size()) >= kMinConversionsPerFrame * static_cast<double>(newFrames_);
    window.oneTurn = window.judged && longWaits * 2 > known.size() && window.turnsPerFrame >= kMinTurnsPerFrame &&
                     window.turnsPerFrame <= kMaxTurnsPerFrame;
    return window;
}

}  // namespace ce::media
