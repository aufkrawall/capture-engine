#pragma once

#include <cstdint>

#include "ddraw_present_policy.h"

// Attaching to a DirectDraw game that is already running.
//
// Its DirectDrawCreate call is over, so the export hooks never see an object, and the proof the bootstrap waits for
// (ShouldSkipDirectDrawBootstrap) can never arrive. A process with a loaded d3d9.dll then got no overlay until the game
// was restarted: a DirectDraw wrapper that renders through its own d3d9.dll loads one always.

namespace ce::ddraw_late_attach {

struct Facts {
    bool higherLevelDevice = false;  // the game was seen creating a Direct3D 8/9 device
    bool higherLevelModule = false;  // d3d9.dll or d3d8.dll is loaded
    bool directDrawObserved = false;
    // The process had a window before CE looked: it is running, not starting.
    bool hadWindow = false;
    bool programImportsDirectDraw = false;
    bool programImportsHigherLevel = false;
    // ddraw.dll comes from Windows, not from the game's folder.
    bool systemRuntime = false;
    // Windows' own Direct3D 6/7 runtime is loaded, which only a game using it brings in.
    bool legacyD3DLoaded = false;
};

enum class Bootstrap {
    Wait,    // nothing says the game uses DirectDraw; its next DirectDrawCreate will
    Probe,   // a DirectDraw object only, for the tables its calls go through
    Full,    // also a primary surface and Direct3D 6/7 devices, for the tables of those
};

constexpr Bootstrap Choose(const Facts& facts) {
    if (!ddraw_present_policy::ShouldSkipDirectDrawBootstrap(facts.higherLevelDevice, facts.higherLevelModule,
                                                             facts.directDrawObserved))
        return Bootstrap::Full;
    if (facts.higherLevelDevice || !facts.hadWindow)
        return Bootstrap::Wait;
    if (facts.systemRuntime && facts.legacyD3DLoaded)
        return Bootstrap::Full;
    // A program can import DirectDraw for one question about video memory and draw with d3d9.dll loaded by hand, and a
    // wrapper may start its renderer with the first device. So no device here and nothing on the screen.
    return facts.programImportsDirectDraw && !facts.programImportsHigherLevel ? Bootstrap::Probe : Bootstrap::Wait;
}

// Which way the CPU-drawn overlay gets into a picture that a DirectDraw wrapper keeps on the GPU.
//
// Blending needs the picture, and locking it waits until the GPU has finished the frame: about 60 ms for each on a
// Gothic II path-tracing mod, whose own frame took 23. The panel copies CE's pixels over the picture without reading it,
// at the price of an opaque background.
class CompositeRoute {
public:
    enum class Way { Blend, Panel, Off };

    // `wrapper`: DirectDraw is not Windows' own, whose surfaces are ordinary memory. `lateAttach`: a restart of the game
    // gives it the fast Direct3D 7 overlay.
    void Configure(bool wrapper, bool lateAttach) {
        wrapper_ = wrapper;
        lateAttach_ = lateAttach;
    }
    Way Current() const { return way_; }

    // One composited presentation: what it cost the game, and the time since the previous one. True when Current() has
    // changed.
    bool Observe(int64_t costUs, int64_t intervalUs) {
        if (!wrapper_ || way_ == Way::Off || settled_ || intervalUs <= 0)
            return false;
        // The cost is part of the interval, so half of it means the overlay takes as long as the rest of the frame.
        expensive_ = costUs * 2 > intervalUs ? expensive_ + 1 : 0;
        if (expensive_ < kConfirmations)
            return false;
        return LeaveCurrent();
    }

    // The wrapper does not take the panel.
    bool PanelFailed() { return way_ == Way::Panel && LeaveCurrent(); }

private:
    static constexpr int kConfirmations = 3;

    bool LeaveCurrent() {
        expensive_ = 0;
        if (way_ == Way::Blend) {
            way_ = Way::Panel;
            return true;
        }
        // Neither way is cheap. A game that can be restarted into the fast one keeps its speed; the others keep the
        // overlay, as before there was a choice.
        settled_ = true;
        way_ = lateAttach_ ? Way::Off : Way::Blend;
        return true;
    }

    Way way_ = Way::Blend;
    bool wrapper_ = false;
    bool lateAttach_ = false;
    bool settled_ = false;
    int expensive_ = 0;
};

}  // namespace ce::ddraw_late_attach
