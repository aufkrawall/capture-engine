#pragma once

#include <cstdint>

namespace ce::dx12_overlay_policy {

// Where CE's overlay goes in the draw order of one FSR FG output, per presenting thread.
//
// AMD composes an output, waits for its display time and then presents it; overlays hooked into the Present chain
// (Steam, RTSS, ReShade) draw inside that Present, above everything the composition drew. CE is last only when it
// submits after them, at the Present itself. That costs a submission of its own on AMD's queue, so it is done only
// while such a layer really draws; otherwise the overlay stays in AMD's own composition.
//
// The overlay may wait for the Present only when that Present is certain to come back to CE: the previous output on
// this thread was composed and then presented, one after the other. A wrong guess would show an output without the
// overlay, which is worse than showing it below another overlay, so one such output ends the waiting for good.
//
//     BeginOutput() -> [NoteWaiting()] -> NoteLayer()* -> EndOutput() or AbandonOutput()
class FsrLayerOrder {
public:
    // Outputs CE keeps drawing last after the newest layer draw. A layer that skips outputs must not pull the overlay
    // above and below itself in turn.
    static constexpr uint32_t kQuietOutputs = 16;

    // The composition of an output begins. True: the overlay may wait for this output's Present.
    bool BeginOutput() {
        const bool previousPresented = previousPresented_ && !open_;
        if (open_ && waiting_)
            Lose();
        previousPresented_ = false;
        open_ = true;
        waiting_ = false;
        layerDrew_ = false;
        return previousPresented && !lostOutput_ && outputsSinceLayer_ < kQuietOutputs;
    }

    // The overlay of the open output now waits for its Present.
    void NoteWaiting() {
        waiting_ = open_;
    }

    // Something other than the composition was submitted for the open output.
    void NoteLayer() {
        layerDrew_ = layerDrew_ || open_;
    }

    // A Present of this thread's swapchain. Without an open output it is one CE saw no composition for, so the order of
    // compositions and Presents has to be observed again.
    void EndOutput() {
        previousPresented_ = open_;
        if (!open_)
            return;
        open_ = false;
        waiting_ = false;
        if (layerDrew_) {
            outputsSinceLayer_ = 0;
        } else if (outputsSinceLayer_ < kQuietOutputs) {
            ++outputsSinceLayer_;
        }
    }

    // This thread shows no output now: none is open any more, and the next one has to be observed again before its
    // overlay may wait.
    void AbandonOutput() {
        if (waiting_)
            Lose();
        open_ = false;
        waiting_ = false;
        layerDrew_ = false;
        previousPresented_ = false;
    }

    // The open output reached its Present without the overlay that waited for it.
    void Lose() {
        lostOutput_ = true;
    }

    bool Open() const {
        return open_;
    }
    bool LayerDrew() const {
        return layerDrew_;
    }
    bool LostOutput() const {
        return lostOutput_;
    }

private:
    uint32_t outputsSinceLayer_ = kQuietOutputs;
    bool open_ = false;
    bool waiting_ = false;
    bool layerDrew_ = false;
    bool previousPresented_ = false;
    bool lostOutput_ = false;
};

// Where the recording's copy of a final-batch output is taken while CE's overlay waits for the Present.
enum class FsrRecordingCopy : uint8_t {
    kWithComposition,        // nothing is recorded, or neither CE's overlay nor the layers belong in the recording
    kAtPresent,              // the layers belong in the recording: after them
    kWithCompositionPainted  // CE's overlay does and the layers do not: before them, the overlay drawn onto the copy
};
constexpr FsrRecordingCopy PlanFsrRecordingCopy(bool recording, bool excludesLayers, bool includesOwnOverlay) {
    if (!recording)
        return FsrRecordingCopy::kWithComposition;
    if (!excludesLayers)
        return FsrRecordingCopy::kAtPresent;
    return includesOwnOverlay ? FsrRecordingCopy::kWithCompositionPainted : FsrRecordingCopy::kWithComposition;
}

}  // namespace ce::dx12_overlay_policy
