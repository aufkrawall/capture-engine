#pragma once

// Proves a frame-generation factor from cadences alone, for a generator whose own evaluation never reaches CE.
//
// One window's ratio of source to output cadence proves nothing. While generation turns on or off, the window holds
// generated and single frames at once and its ratio passes through every factor in between: 4x read 2x, 6x read 2x
// and 3x (sessions 20261220_154614 and 20261220_214808). A change of the base rate does the same, because the output
// window turns over faster than the source window. So a factor counts only once it has been read for longer than
// either window needs to turn over, without another factor in between. Ratios between two factors neither help nor
// hurt: a real 3x reads that way now and then (session dargo8). One output per source frame ends the attempt, or the
// readings on the way into and out of many menus would add up to a proof.

#include "application_tag_cadence.h"

namespace ce::system_latency {

class GeneratorFactorMeasurement {
public:
    // Twice the source window, which is the slower of the two to turn over.
    static constexpr int kProvingSourceFrames = 64;

    // What comes next does not continue what was observed so far.
    void Restart() {
        *this = {};
    }

    // One interval between two outputs that were both flips of the process itself, and the source cadence at that time
    // (0 = unknown).
    void Observe(int64_t outputIntervalUs, int64_t sourceIntervalUs) {
        outputs_.Push(outputIntervalUs);
        if (outputs_.Size() < ApplicationTagCadence::kMinIntervalsForMultiplier)
            return;
        const int64_t outputCadenceUs = CadenceIntervalRing(outputs_);
        const int factor = ResolveMeasuredFGMultiplier(sourceIntervalUs, outputCadenceUs);
        if (factor < 2) {
            if (IsBelowGeneratedOutputRatio(sourceIntervalUs, outputCadenceUs)) {
                candidate_ = 0;
                readings_ = 0;
                if (++belowRatioReadings_ >= kProvingSourceFrames) {
                    belowRatioReadings_ = kProvingSourceFrames;
                    proven_ = 0;
                }
            }
            return;
        }
        belowRatioReadings_ = 0;
        if (factor != candidate_) {
            candidate_ = factor;
            readings_ = 0;
        }
        if (++readings_ < kProvingSourceFrames * factor)
            return;
        readings_ = kProvingSourceFrames * factor;
        proven_ = factor;
    }

    // The last proven factor; 0 before there is one.
    int Proven() const {
        return proven_;
    }

private:
    ValueRing<32> outputs_;
    int candidate_ = 0;
    int readings_ = 0;
    int belowRatioReadings_ = 0;
    int proven_ = 0;
};

}  // namespace ce::system_latency
