#pragma once

#ifndef DIRECTDRAW_VERSION
#define DIRECTDRAW_VERSION 0x0700
#endif

#include <windows.h>
#include <ddraw.h>

#include "ddraw_present_policy.h"

// The policy's view of a DirectDraw pixel format. This toolchain's <ddraw.h> spells only DDPF_PALETTEINDEXED4/TO8; the
// plain palettized flag (documented as DDPF_PALETTEINDEXED) is unnamed there.
inline ce::ddraw_present_policy::SurfacePixelFormat DescribeDirectDrawPixelFormat(const DDPIXELFORMAT& format) {
    constexpr DWORD kPaletteIndexed = 0x00000020;
    ce::ddraw_present_policy::SurfacePixelFormat described;
    described.rgb = (format.dwFlags & DDPF_RGB) != 0;
    described.alphaPixels = (format.dwFlags & DDPF_ALPHAPIXELS) != 0;
    described.paletteIndexed = (format.dwFlags & kPaletteIndexed) != 0;
    described.bitCount = format.dwRGBBitCount;
    described.redMask = format.dwRBitMask;
    described.greenMask = format.dwGBitMask;
    described.blueMask = format.dwBBitMask;
    described.alphaMask = format.dwRGBAlphaBitMask;
    return described;
}
