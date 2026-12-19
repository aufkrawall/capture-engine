#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace ce::audio {

// Covers holes in a source's sound, at the 48 kHz of the mix. Windows or a driver sometimes loses a packet of 10 ms, and
// silence in its place is heard as a click or a dropout although the length is right. A short hole is bridged instead:
// the sound before it goes on with its own period, the sound after it is continued backwards the same way, and one
// fades into the other, so both edges are seamless. What is bridged fades out where a hole is longer than a period can
// be repeated unnoticed. After a long hole, which is a pause and not a loss, the sound only ends softly.
class GapConcealer {
public:
    static constexpr size_t kLongestBridge = 5760;  // 120 ms

    struct Statistics {
        uint64_t bridges = 0;
        uint64_t samples = 0;
    };

    // What comes next does not follow what was heard so far.
    void Reset() {
        history_.clear();
    }

    // Interleaved sound as it is written to the timeline.
    void Heard(const float* samples, size_t frames, int channels);

    // Writes the sound for a hole of `gapFrames` in front of `next`, which the caller reports as heard afterwards. True:
    // `next` continues it seamlessly. False: `next` begins after silence and has to be faded in.
    bool Fill(float* gap, size_t gapFrames, const float* next, size_t nextFrames, int channels);

    const Statistics& Stats() const {
        return stats_;
    }

private:
    std::vector<float> history_;  // the last sound, as much as the longest period takes
    int channels_ = 0;
    Statistics stats_;
};

}  // namespace ce::audio
