#pragma once

#include <cstdint>

#include "common/ipc/renderer_output.h"

// Frame generation in a renderer process CE is not in.
//
// Every Present the hook counts in such a game is a frame the game made; the renderer presents those and the generated
// ones. So the renderer's rate over the game's is the factor, measured over the same two seconds. It counts as frame
// generation only when it stays at a whole number of 2 or more and the renderer has a generator loaded: a bridge that
// repeats pictures on its own could reach a whole number too, and a loaded generator alone may be idle.

namespace ce::renderer_generation {

struct Verdict {
    int multiplier = 1;  // 1: nothing is generated
    renderer_output::Generator generator = renderer_output::Generator::None;
    float baseFps = 0.0f;
    float outputFps = 0.0f;
};

class Detector {
public:
    // Once per overlay frame. `report` is SharedDisplayTiming::rendererOutput, `ownFrames` the game's frames since the
    // start. True when Current() has changed, the rates included.
    bool Observe(uint64_t report, uint64_t ownFrames, int64_t nowUs);
    const Verdict& Current() const { return verdict_; }

private:
    bool Forget();
    bool Judge(const renderer_output::Report& report, uint64_t frames, int64_t elapsedUs);

    Verdict verdict_;
    uint64_t lastReport_ = 0;
    uint64_t framesAtReport_ = 0;
    int64_t reportUs_ = 0;
    int candidate_ = 1;
    bool unnamedLogged_ = false;
};

}  // namespace ce::renderer_generation
