#pragma once

#include "common/ipc/shared_defs.h"

// Whether the game's frames of one recording are HDR. A game sometimes makes a new swapchain and sets its colours where
// the hook does not see it: on an HDR display nobody can say what its pixels are then. A game does not leave HDR by that,
// so such frames are taken for what its frames before them were. One thread uses it.
class RecordedFrameColor {
public:
    struct Verdict {
        bool hdr = false;
        bool unknown = false;  // nobody can say; `hdr` is the state before, or SDR without one
    };

    // `displayIsHdr`: that of the display the frame was presented on.
    Verdict Judge(const SourceClaim& source, uint32_t captureFlags, bool displayIsHdr) {
        if ((captureFlags & SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED) != 0 && displayIsHdr)
            return {source == source_ && hdr_, true};
        source_ = source;
        hdr_ = FramePresentsHdrOn(captureFlags, displayIsHdr);
        return {hdr_, false};
    }

private:
    SourceClaim source_;  // whose state it is
    bool hdr_ = false;
};
