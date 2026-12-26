#pragma once

#include "common/ipc/shared_defs_detail/presented_color_reports.h"
#include "presentation_color.h"

namespace ce::presentation_color {

// A presentation contract as media and screenshots get to know it.
inline PresentedColor ReportedColor(const PresentationContract& contract) {
    if (contract.encoding == Encoding::Unsupported)
        return PresentedColor::Undeclared;
    if (contract.colorSpaceUnknown) {
        return contract.encoding == Encoding::LinearScRgb ? PresentedColor::UndeclaredScRgb
                                                          : PresentedColor::Undeclared;
    }
    return IsHDR(contract.encoding) ? PresentedColor::Hdr : PresentedColor::Sdr;
}

}  // namespace ce::presentation_color
