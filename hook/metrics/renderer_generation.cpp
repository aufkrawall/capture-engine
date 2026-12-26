#include "renderer_generation.h"

#include <cmath>

#include "hook/runtime/hook_common.h"

namespace ce::renderer_generation {
namespace {

using renderer_output::Generator;

constexpr int kMaxMultiplier = 6;
// How far the measured ratio may be from a whole number. The two rates cover the same length of time, but not to the
// frame: at 20 fps one frame more or less in two seconds is 2.5%.
constexpr float kTolerance = 0.08f;
// Too few frames to compare: a loading screen, or a game that stands still.
constexpr uint64_t kMinFrames = 10;
// The service reports every two seconds or so; without a report for this long there is nothing to go by.
constexpr int64_t kReportLostUs = 10'000'000;

const char* NameOf(Generator generator) {
    switch (generator) {
        case Generator::Dlss:
            return "DLSS";
        case Generator::Fsr:
            return "FSR";
        case Generator::Xe:
            return "XeSS";
        default:
            return "of an unknown kind";
    }
}

}  // namespace

bool Detector::Forget() {
    const bool changed = verdict_.multiplier >= 2;
    if (changed)
        HookLogImportant("[Overlay] The separate renderer is no longer reported: frame generation reads off");
    *this = Detector{};
    return changed;
}

bool Detector::Observe(uint64_t report, uint64_t ownFrames, int64_t nowUs) {
    if (report == 0 || (report == lastReport_ && nowUs - reportUs_ > kReportLostUs)) {
        const bool changed = Forget();
        lastReport_ = report;  // the same lost report is not a new one
        reportUs_ = nowUs;
        framesAtReport_ = ownFrames;
        return changed;
    }
    if (report == lastReport_)
        return false;

    const auto next = renderer_output::Decode(report);
    // Only two neighbouring reports have a window between them that the game's frames were counted over too.
    const bool neighbours =
        lastReport_ != 0 && next.sequence == renderer_output::NextSequence(renderer_output::Decode(lastReport_).sequence);
    const uint64_t frames = ownFrames - framesAtReport_;
    const int64_t elapsedUs = nowUs - reportUs_;
    lastReport_ = report;
    framesAtReport_ = ownFrames;
    reportUs_ = nowUs;
    return neighbours && elapsedUs > 0 && Judge(next, frames, elapsedUs);
}

bool Detector::Judge(const renderer_output::Report& report, uint64_t frames, int64_t elapsedUs) {
    if (frames < kMinFrames)
        return false;
    const float baseFps = static_cast<float>(static_cast<double>(frames) * 1e6 / static_cast<double>(elapsedUs));
    const float outputFps = static_cast<float>(report.presentsPer1000s) / 1000.0f;
    const float ratio = outputFps / baseFps;
    const int nearest = static_cast<int>(std::lround(ratio));
    int measured = 0;  // no whole number: the rates changed within the window
    if (nearest <= 1)
        measured = 1;
    else if (nearest <= kMaxMultiplier && std::fabs(ratio / static_cast<float>(nearest) - 1.0f) <= kTolerance)
        measured = nearest;

    if (measured >= 2 && report.generator == Generator::None) {
        if (!unnamedLogged_)
            HookLogImportant("[Overlay] The separate renderer presents %.1f a second for the game's %.1f, but has no known "
                             "frame generator loaded: not shown as frame generation", outputFps, baseFps);
        unnamedLogged_ = true;
        measured = 1;
    }

    // Two windows in a row, so a scene change never flips the overlay's status.
    const bool confirmed = measured != 0 && measured == candidate_;
    candidate_ = measured;
    Verdict updated = verdict_;
    if (confirmed) {
        updated.multiplier = measured;
        updated.generator = measured >= 2 ? report.generator : Generator::None;
    }
    if (updated.multiplier != verdict_.multiplier || updated.generator != verdict_.generator) {
        if (updated.multiplier >= 2)
            HookLogImportant("[Overlay] Frame generation (%s) in the separate renderer: %dx, %.1f presents a second for "
                             "the game's %.1f", NameOf(updated.generator), updated.multiplier, outputFps, baseFps);
        else
            HookLogImportant("[Overlay] No frame generation in the separate renderer any more: %.1f presents a second for "
                             "the game's %.1f", outputFps, baseFps);
    } else if (verdict_.multiplier < 2) {
        return false;
    }
    updated.baseFps = updated.multiplier >= 2 ? baseFps : 0.0f;
    updated.outputFps = updated.multiplier >= 2 ? outputFps : 0.0f;
    verdict_ = updated;
    return true;
}

}  // namespace ce::renderer_generation
