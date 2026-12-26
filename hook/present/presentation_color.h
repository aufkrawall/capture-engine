#pragma once

namespace ce::presentation_color {

// Describes the pixels stored in a presentation image. The storage format is
// deliberately not part of this enum: R10G10B10A2 can carry either SDR/709 or
// HDR10/PQ, and FP16 only means scRGB when the presentation contract says so.
enum class Encoding {
    Sdr709,
    LinearScRgb,
    Hdr10Pq,
    Unsupported,
};

// A presentation's encoding and whether CE saw how it was established. With `colorSpaceUnknown`, `encoding` is
// DXGI's default for the format, and one of two things is open. R10G10B10A2: the swapchain had presented before
// CE could see its colour space set and never set it since (DXGI has no getter), so the game may well be
// presenting HDR10 although the default is SDR (session 20261212_092059). FP16: the game declared nothing, so the
// pixels are linear scRGB for certain, but only an HDR display shows them as HDR.
struct PresentationContract {
    Encoding encoding = Encoding::Unsupported;
    bool colorSpaceUnknown = false;

    PresentationContract() = default;
    // Implicit on purpose: an encoding a route knows for certain (Vulkan, D3D9, OpenGL) is a contract.
    PresentationContract(Encoding knownEncoding, bool unknown = false)  // NOLINT(google-explicit-constructor)
        : encoding(knownEncoding), colorSpaceUnknown(unknown) {}
};

inline bool IsHDR(Encoding encoding) {
    return encoding == Encoding::LinearScRgb || encoding == Encoding::Hdr10Pq;
}

inline constexpr int kOverlayModeSdr = 0;            // sRGB values written to a UNORM target (no hardware OETF)
inline constexpr int kOverlayModeLinearScRgb = 1;    // linear Rec.709 scaled to paperWhite / 80 (FP16 scRGB)
inline constexpr int kOverlayModeHdr10Pq = 2;        // Rec.2020 + ST 2084 PQ (R10G10B10A2 HDR10)
inline constexpr int kOverlayModeSdrSrgbTarget = 3;  // linear Rec.709 [0,1] for hardware _SRGB render targets

inline int OverlayMode(Encoding encoding, bool srgbRenderTarget = false) {
    switch (encoding) {
        case Encoding::LinearScRgb:
            return kOverlayModeLinearScRgb;
        case Encoding::Hdr10Pq:
            return kOverlayModeHdr10Pq;
        default:
            return srgbRenderTarget ? kOverlayModeSdrSrgbTarget : kOverlayModeSdr;
    }
}

inline int ResolveOverlayMode(bool isHDR, bool is10BitPqTarget, bool srgbRenderTarget) {
    if (isHDR) {
        return is10BitPqTarget ? kOverlayModeHdr10Pq : kOverlayModeLinearScRgb;
    }
    return srgbRenderTarget ? kOverlayModeSdrSrgbTarget : kOverlayModeSdr;
}

inline const char* DescribeOverlayMode(int mode) {
    switch (mode) {
        case kOverlayModeSdr:
            return "SDR-UNORM";
        case kOverlayModeLinearScRgb:
            return "scRGB";
        case kOverlayModeHdr10Pq:
            return "HDR10-PQ";
        case kOverlayModeSdrSrgbTarget:
            return "SDR-sRGB";
        default:
            return "unknown";
    }
}

inline const char* Describe(Encoding encoding) {
    switch (encoding) {
        case Encoding::Sdr709:
            return "SDR-G22-P709";
        case Encoding::LinearScRgb:
            return "scRGB-linear-P709";
        case Encoding::Hdr10Pq:
            return "HDR10-PQ-P2020";
        default:
            return "unsupported";
    }
}

}  // namespace ce::presentation_color
