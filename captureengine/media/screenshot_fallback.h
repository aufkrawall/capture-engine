#pragma once

#include "common/ipc/shared_defs.h"
#include "common/logging/logging.h"

namespace ce::screenshot {

// A desktop request has no owner. A failed hook request still belongs to the original attachment, even if a
// different game has taken its place and looks stable for the entire desktop readback.
template <typename ReadSource, typename Capture>
bool CaptureDesktopFallback(SourceClaim requested, ReadSource&& readSource, Capture&& capture) {
    const auto stillCurrent = [&] {
        if (!requested)
            return true;
        const auto current = readSource();
        if (SourceClaim{current.pid, current.attachment} == requested)
            return true;
        LogWarn("[Screenshot] Source changed during automatic screenshot (pid=%u attachment=%u); skipping desktop image",
                requested.pid, requested.attachment);
        return false;
    };
    return stillCurrent() && capture() && stillCurrent();
}

}  // namespace ce::screenshot
