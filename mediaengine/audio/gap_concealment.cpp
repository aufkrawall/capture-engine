#include "gap_concealment.h"

#include <algorithm>
#include <cmath>

namespace ce::audio {
namespace {

constexpr size_t kShortestPeriod = 120;  // 2.5 ms
constexpr size_t kLongestPeriod = 960;   // 20 ms
constexpr size_t kCompared = 240;        // 5 ms of the edge have to fit what precedes them one period earlier
constexpr size_t kHistory = kLongestPeriod + kCompared;
constexpr size_t kLeast = 3 * kShortestPeriod;  // less sound than this says nothing about its period
constexpr float kPeriodic = 0.5f;               // a worse fit is noise, which is repeated at the longest interval
constexpr size_t kSeam = 48;                    // 1 ms to let the step between two repetitions vanish
constexpr size_t kHold = 480;                   // 10 ms at full level,
constexpr size_t kGone = 2880;                  // silent after 60 ms
constexpr size_t kSoftEnd = 144;                // 3 ms
constexpr float kPi = 3.14159265358979323846f;

// Falls from one to zero over `length`.
float Fall(size_t position, size_t length) {
    return position >= length
               ? 0.0f
               : 0.5f * (1.0f + std::cos(kPi * (static_cast<float>(position) + 0.5f) / static_cast<float>(length)));
}

// The distance at which the end of `sound` repeats best.
size_t Period(const std::vector<float>& sound, size_t frames, size_t channels) {
    std::vector<float> mono(frames, 0.0f);
    for (size_t frame = 0; frame < frames; ++frame) {
        for (size_t channel = 0; channel < channels; ++channel)
            mono[frame] += sound[frame * channels + channel];
    }
    const size_t compared = std::min(kCompared, frames / 3);
    const size_t longest = std::min(kLongestPeriod, frames - compared);
    const float* edge = mono.data() + frames - compared;
    float edgeEnergy = 0.0f;
    for (size_t index = 0; index < compared; ++index)
        edgeEnergy += edge[index] * edge[index];
    size_t best = longest;
    float bestFit = kPeriodic;
    for (size_t lag = kShortestPeriod; lag <= longest; ++lag) {
        float product = 0.0f;
        float energy = 0.0f;
        for (size_t index = 0; index < compared; ++index) {
            const float earlier = *(edge + index - lag);
            product += edge[index] * earlier;
            energy += earlier * earlier;
        }
        const float fit = product / std::sqrt(energy * edgeEnergy + 1e-20f);
        if (fit > bestFit) {
            bestFit = fit;
            best = lag;
        }
    }
    return best;
}

// Goes on where `sound` ends, by repeating its last period.
bool Continue(const std::vector<float>& sound, size_t channels, std::vector<float>& out, size_t frames) {
    const size_t known = sound.size() / channels;
    if (known < kLeast)
        return false;
    const size_t period = Period(sound, known, channels);
    const float* last = sound.data() + (known - 1) * channels;
    const float* repeated = sound.data() + (known - period) * channels;
    out.resize(frames * channels);
    for (size_t frame = 0; frame < frames; ++frame) {
        const size_t position = frame % period;
        const float seam = position < kSeam ? 1.0f - static_cast<float>(position) / kSeam : 0.0f;
        for (size_t channel = 0; channel < channels; ++channel) {
            // What came before the repeated part differs from what comes before it now; that step is let go slowly.
            const float before = *(repeated + channel - channels);
            out[frame * channels + channel] =
                repeated[position * channels + channel] + seam * (last[channel] - before);
        }
    }
    return true;
}

}  // namespace

void GapConcealer::Heard(const float* samples, size_t frames, int channels) {
    if (!samples || channels <= 0 || frames == 0)
        return;
    if (channels != channels_) {
        history_.clear();
        channels_ = channels;
    }
    const size_t width = static_cast<size_t>(channels);
    const size_t taken = std::min(frames, kHistory) * width;
    const size_t kept = std::min(history_.size(), kHistory * width - taken);
    history_.erase(history_.begin(), history_.end() - static_cast<std::ptrdiff_t>(kept));
    history_.insert(history_.end(), samples + frames * width - taken, samples + frames * width);
}

bool GapConcealer::Fill(float* gap, size_t gapFrames, const float* next, size_t nextFrames, int channels) {
    if (!gap || channels <= 0 || gapFrames == 0)
        return false;
    const size_t width = static_cast<size_t>(channels);
    std::fill(gap, gap + gapFrames * width, 0.0f);
    const bool bridge = gapFrames <= kLongestBridge;
    bool joined = false;
    std::vector<float> onward;
    const size_t audible = std::min(gapFrames, bridge ? kGone : kSoftEnd);
    if (channels == channels_ && Continue(history_, width, onward, audible)) {
        for (size_t frame = 0; frame < audible; ++frame) {
            float level = Fall(frame, bridge ? gapFrames : kSoftEnd);
            if (bridge && frame >= kHold)
                level *= Fall(frame - kHold, kGone - kHold);
            for (size_t channel = 0; channel < width; ++channel)
                gap[frame * width + channel] = onward[frame * width + channel] * level;
        }
        if (bridge && next) {
            // The same for what comes after the hole, with time running backwards.
            const size_t known = std::min(nextFrames, kHistory);
            std::vector<float> mirrored(known * width);
            for (size_t frame = 0; frame < known; ++frame)
                std::copy_n(next + frame * width, width, mirrored.data() + (known - 1 - frame) * width);
            std::vector<float> backward;
            if (Continue(mirrored, width, backward, audible)) {
                joined = true;
                for (size_t frame = 0; frame < audible; ++frame) {
                    float level = Fall(frame, gapFrames);
                    if (frame >= kHold)
                        level *= Fall(frame - kHold, kGone - kHold);
                    float* at = gap + (gapFrames - 1 - frame) * width;
                    for (size_t channel = 0; channel < width; ++channel)
                        at[channel] += backward[frame * width + channel] * level;
                }
                ++stats_.bridges;
                stats_.samples += gapFrames;
            }
        }
    }
    Heard(gap, gapFrames, channels);
    return joined;
}

}  // namespace ce::audio
