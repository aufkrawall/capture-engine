#include "ddraw_hook_composite_state.h"

#include "ddraw_late_attach.h"

// Overlay composite for the DirectDraw/DX6/DX7 compatibility route.
//
// There is no GPU path from a D3D9Ex device into a DirectDraw surface, so the
// overlay's pixels are produced by the CPU rasterizer and blended into the
// surface the presentation publishes. What lands in the surface is never
// "sprite over whatever is there": the composite keeps the application's
// backdrop under CE's rectangle and compares the surface bytes against the last
// composite before deciding either way. That is what makes a repeat presentation
// idempotent - the same pixels are written no matter how many times the same
// image is composited - while the frame-time graph keeps moving.
//
// Cost is bounded by the dirty rectangle. When the application has not written
// the region (tracked through the hooked Lock, Blt, BltFast, GetDC and Flip
// paths) and only the graph sprite changed, only the graph's band is locked and
// rewritten; when nothing changed at all, no lock happens.

namespace {

namespace policy = ce::ddraw_present_policy;
using ce::ddraw_present_policy::Rect;
using ce::ddraw_present_policy::PresentKind;

constexpr int kCompositeRegionAlignment = 64;

void AccumulateMicroseconds(std::atomic<uint64_t>& total, std::atomic<uint32_t>& maximum, int64_t microseconds) {
    if (microseconds <= 0)
        return;
    total.fetch_add(static_cast<uint64_t>(microseconds), std::memory_order_relaxed);
    uint32_t previous = maximum.load(std::memory_order_relaxed);
    const auto observed = static_cast<uint32_t>(microseconds);
    while (observed > previous &&
           !maximum.compare_exchange_weak(previous, observed, std::memory_order_relaxed)) {
    }
}

// Canonical storage is 0xAARRGGBB, the layout the rasterizer already produces
// and the native layout of a standard 32-bit DirectDraw surface. The formats
// the composite can write are the policy table (ddraw_present_policy.h); an
// unusual channel layout is rejected instead of silently writing swapped
// colours.

// The palette snapshot the current composite pass expands indices through.
// Taken fresh per pass: caching it would need invalidation on both SetPalette
// and IDirectDrawPalette::SetEntries (an 8-bit palette fade mutates entries
// with no SetPalette call anywhere), and one GetEntries per pass is nothing
// against the surface lock the pass already takes. What the pass writes back is
// recorded as what the next pass expands it to, so a palette change between
// passes reads as application-modified and self-corrects.
uint32_t FetchSurfacePalette(IDirectDrawSurface7* surface, uint32_t* palette, uint32_t capacity) {
    if (!surface || !palette || capacity == 0)
        return 0;
    IDirectDrawPalette* object = nullptr;
    if (FAILED(surface->GetPalette(&object)) || !object)
        return 0;
    PALETTEENTRY entries[256] = {};
    const HRESULT hr = object->GetEntries(0, 0, 256, entries);
    object->Release();
    if (FAILED(hr))
        return 0;
    const uint32_t count = capacity < 256u ? capacity : 256u;
    for (uint32_t i = 0; i < count; ++i) {
        palette[i] = 0xFF000000u | (static_cast<uint32_t>(entries[i].peRed) << 16) |
                     (static_cast<uint32_t>(entries[i].peGreen) << 8) | static_cast<uint32_t>(entries[i].peBlue);
    }
    return count;
}

uint8_t QuantizeToPalette(uint32_t color, const uint32_t* palette, uint32_t paletteCount,
                          std::unordered_map<uint32_t, uint8_t>& cache) {
    const auto cached = cache.find(color);
    if (cached != cache.end())
        return cached->second;
    const uint8_t index = static_cast<uint8_t>(policy::NearestPaletteIndex(color, palette, paletteCount));
    cache.emplace(color, index);
    return index;
}

DDrawCapture::DDrawCompositeState::SurfaceState* FindSurfaceState(
    DDrawCapture::DDrawCompositeState& state, uintptr_t identity) {
    for (auto& candidate : state.surfaces) {
        if (candidate.identity == identity)
            return &candidate;
    }
    return nullptr;
}

DDrawCapture::DDrawCompositeState::SurfaceState* AcquireSurfaceState(
    DDrawCapture::DDrawCompositeState& state, uintptr_t identity) {
    if (auto* existing = FindSurfaceState(state, identity)) {
        existing->lastUse = ++state.useCounter;
        return existing;
    }

    DDrawCapture::DDrawCompositeState::SurfaceState* entry = nullptr;
    if (state.surfaces.size() < DDrawCapture::DDrawCompositeState::kMaxSurfaceStates) {
        state.surfaces.push_back({});
        entry = &state.surfaces.back();
    } else {
        entry = &*std::min_element(state.surfaces.begin(), state.surfaces.end(), [](const auto& a, const auto& b) {
            return a.lastUse < b.lastUse;
        });
        *entry = {};
    }
    entry->identity = identity;
    entry->lastUse = ++state.useCounter;
    return entry;
}

void ResizeSurfaceState(DDrawCapture::DDrawCompositeState::SurfaceState& entry, const Rect& region) {
    const Rect previous = entry.region;
    const bool preserve = entry.valid && !previous.IsEmpty() &&
                          entry.backdrop.size() == static_cast<size_t>(previous.right - previous.left) *
                                                       static_cast<size_t>(previous.bottom - previous.top) &&
                          entry.lastComposite.size() == entry.backdrop.size();
    const int width = region.right - region.left;
    const int height = region.bottom - region.top;
    std::vector<uint32_t> backdrop(static_cast<size_t>(width) * height, 0u);
    std::vector<uint32_t> lastComposite(backdrop.size(), 0u);

    if (preserve) {
        const Rect overlap = policy::IntersectRect(previous, region);
        const int previousWidth = previous.right - previous.left;
        const int copyWidth = overlap.right - overlap.left;
        for (int y = overlap.top; y < overlap.bottom; ++y) {
            const size_t source = static_cast<size_t>(y - previous.top) * previousWidth + overlap.left - previous.left;
            const size_t destination = static_cast<size_t>(y - region.top) * width + overlap.left - region.left;
            std::copy_n(entry.backdrop.data() + source, copyWidth, backdrop.data() + destination);
            std::copy_n(entry.lastComposite.data() + source, copyWidth, lastComposite.data() + destination);
        }
    }

    entry.region = region;
    entry.backdrop = std::move(backdrop);
    entry.lastComposite = std::move(lastComposite);
    entry.valid = preserve;
}

// One lock/write pass over `dirty`, a sub-rectangle of `writeRegion`.
//
// When `entry.valid` is set, every pixel read is compared against the composite
// CE wrote there last time: equal means the application has not changed it since
// and the saved backdrop is authoritative, different means what was read is the
// application's new frame and becomes the backdrop. When the state is not valid
// there is no proof, so everything read is taken as the application's.
bool WriteCompositeRegion(DDrawCapture::DDrawCompositeState::SurfaceState& entry,
                          IDirectDrawSurface7* surface, const Rect& writeRegion, const Rect& dirty,
                          const std::vector<uint32_t>& sprite, bool restoreOnly,
                          bool preserveNativeOverlayState, std::vector<uint32_t>& rowScratch,
                          std::vector<uint16_t>& packedRowScratch, std::vector<uint8_t>& byteRowScratch,
                          std::unordered_map<uint32_t, uint8_t>& paletteQuantizeCache) {
    const uint32_t regionWidth = static_cast<uint32_t>(writeRegion.right - writeRegion.left);
    const uint32_t dirtyWidth = static_cast<uint32_t>(dirty.right - dirty.left);
    const uint32_t dirtyHeight = static_cast<uint32_t>(dirty.bottom - dirty.top);
    if (dirtyWidth == 0 || dirtyHeight == 0)
        return true;

    RECT lockRect = {dirty.left, dirty.top, dirty.right, dirty.bottom};
    DDSURFACEDESC2 desc = {};
    desc.dwSize = sizeof(desc);

    const int64_t lockStartUs = PerfLogger::GetQpcUs();
    // DDLOCK_NOSYSLOCK is not an optimization and must never be dropped. Without
    // it a DDLOCK_WAIT lock takes the Win16 lock, and this call runs on the
    // application's render thread inside its present, with a co-resident
    // overlay and a message pump in the same process. Gothic II session
    // 20260916_005504 is that shape: this lock started returning E_FAIL, and
    // the render thread never came back out of the presentation a second later.
    // A lock CE cannot take without the system lock is a frame CE does not
    // composite - the caller already treats failure that way.
    const HRESULT lockHr =
        surface->Lock(&lockRect, &desc, DDLOCK_WAIT | DDLOCK_SURFACEMEMORYPTR | DDLOCK_NOSYSLOCK, nullptr);
    const int64_t lockUs = PerfLogger::GetQpcUs() - lockStartUs;
    if (FAILED(lockHr) || !desc.lpSurface) {
        static std::atomic<int> s_lockFailLogCount{0};
        if (s_lockFailLogCount.fetch_add(1, std::memory_order_relaxed) < 4) {
            HookLogImportant("DDraw: Overlay composite could not lock the presented surface (hr=0x%08lx)", lockHr);
        }
        // The write marks were consumed before the lock; put the region back so
        // the next presentation retries instead of trusting a stale backdrop.
        RequeueDirectDrawSurfaceWrite(surface);
        return false;
    }

    const uint32_t* spriteRow = sprite.empty() ? nullptr : sprite.data();
    uint8_t* base = static_cast<uint8_t*>(desc.lpSurface);
    const uint32_t bits = desc.ddpfPixelFormat.dwRGBBitCount;
    const policy::SurfaceEncoding encoding =
        policy::ClassifySurfacePixelFormat(DescribeDirectDrawPixelFormat(desc.ddpfPixelFormat));
    bool wrote = false;

    // A locked DirectDraw surface is video memory. Reading it one pixel at a
    // time, interleaved with stores to the same addresses, is the worst access
    // pattern that hardware has: every read is an uncached round trip and every
    // store breaks up write combining. Gothic II session 20260916_014133
    // measured 3.2 ms average and 44 ms peak inside this write, on the
    // application's render thread. One linear copy out, the arithmetic in
    // ordinary cached memory, one linear copy back keeps both streams
    // sequential and leaves the result identical. A 16-bit surface copies the
    // packed row the same way and expands and repacks it in cached memory - the
    // conversion is not a reason to touch video memory per pixel.
    const bool direct888 = encoding == policy::SurfaceEncoding::Rgb888;
    const bool is565 = encoding == policy::SurfaceEncoding::Rgb565;
    const bool packed16 = is565 || encoding == policy::SurfaceEncoding::Rgb555;
    const bool rgb24 = encoding == policy::SurfaceEncoding::Rgb24;
    const bool palette8 = encoding == policy::SurfaceEncoding::Palette8;
    const uint32_t bytesPerPixel =
        direct888 ? 4u : packed16 ? 2u : rgb24 ? 3u : palette8 ? 1u : 0u;
    // A palettized surface is written through the palette it displays with;
    // without one there is no colour CE could write.
    uint32_t palette[256] = {};
    const uint32_t paletteCount = palette8 ? FetchSurfacePalette(surface, palette, 256u) : 0u;
    const bool writableFormat = bytesPerPixel != 0 && (!palette8 || paletteCount != 0);
    if (writableFormat) {
        try {
            rowScratch.resize(dirtyWidth);
            if (packed16)
                packedRowScratch.resize(dirtyWidth);
            if (rgb24 || palette8)
                byteRowScratch.resize(static_cast<size_t>(dirtyWidth) * bytesPerPixel);
            if (palette8)
                paletteQuantizeCache.clear();
        } catch (...) {
            rowScratch.clear();
            packedRowScratch.clear();
            byteRowScratch.clear();
            paletteQuantizeCache.clear();
        }
    }

    const bool scratchReady =
        rowScratch.size() == dirtyWidth && (!packed16 || packedRowScratch.size() == dirtyWidth) &&
        (!(rgb24 || palette8) || byteRowScratch.size() == static_cast<size_t>(dirtyWidth) * bytesPerPixel);
    if (writableFormat && scratchReady) {
        const int32_t pitch = desc.lPitch;
        const size_t rowBytes = static_cast<size_t>(dirtyWidth) * bytesPerPixel;
        for (uint32_t y = 0; y < dirtyHeight; ++y) {
            const uint32_t regionY = static_cast<uint32_t>(dirty.top + static_cast<int>(y)) -
                                     static_cast<uint32_t>(writeRegion.top);
            const size_t rowIndex = static_cast<size_t>(regionY) * regionWidth +
                                    static_cast<size_t>(dirty.left - writeRegion.left);
            uint8_t* row = base + static_cast<ptrdiff_t>(y) * pitch;
            const uint32_t* spritePixels = spriteRow ? spriteRow + rowIndex : nullptr;

            if (direct888) {
                memcpy(rowScratch.data(), row, rowBytes);
            } else if (packed16) {
                memcpy(packedRowScratch.data(), row, rowBytes);
                for (uint32_t x = 0; x < dirtyWidth; ++x) {
                    rowScratch[x] = is565 ? policy::ExpandRgb565(packedRowScratch[x])
                                          : policy::ExpandRgb555(packedRowScratch[x]);
                }
            } else if (rgb24) {
                memcpy(byteRowScratch.data(), row, rowBytes);
                for (uint32_t x = 0; x < dirtyWidth; ++x) {
                    uint32_t packed = 0;
                    memcpy(&packed, byteRowScratch.data() + static_cast<size_t>(x) * 3u, 3u);
                    rowScratch[x] = policy::ExpandRgb24(packed);
                }
            } else {
                memcpy(byteRowScratch.data(), row, rowBytes);
                for (uint32_t x = 0; x < dirtyWidth; ++x) {
                    rowScratch[x] = policy::ExpandPaletteIndex(byteRowScratch[x], palette, paletteCount);
                }
            }

            policy::ComposeCompositeSpan(rowScratch.data(), dirtyWidth, spritePixels,
                                         entry.backdrop.data() + rowIndex, entry.lastComposite.data() + rowIndex,
                                         entry.valid, restoreOnly);

            if (direct888) {
                memcpy(row, rowScratch.data(), rowBytes);
            } else if (packed16) {
                for (uint32_t x = 0; x < dirtyWidth; ++x) {
                    const uint16_t packed =
                        is565 ? policy::PackRgb565(rowScratch[x]) : policy::PackRgb555(rowScratch[x]);
                    packedRowScratch[x] = packed;
                    // Keep exactly what the next lock expands from the surface.
                    // Comparing against the higher-precision blend result made
                    // every 16-bit frame look application-modified.
                    entry.lastComposite[rowIndex + x] =
                        is565 ? policy::ExpandRgb565(packed) : policy::ExpandRgb555(packed);
                }
                memcpy(row, packedRowScratch.data(), rowBytes);
            } else if (rgb24) {
                for (uint32_t x = 0; x < dirtyWidth; ++x) {
                    const uint32_t packed = policy::PackRgb24(rowScratch[x]);
                    uint8_t* pixel = byteRowScratch.data() + static_cast<size_t>(x) * 3u;
                    pixel[0] = static_cast<uint8_t>(packed);
                    pixel[1] = static_cast<uint8_t>(packed >> 8);
                    pixel[2] = static_cast<uint8_t>(packed >> 16);
                    entry.lastComposite[rowIndex + x] = policy::ExpandRgb24(packed);
                }
                memcpy(row, byteRowScratch.data(), rowBytes);
            } else {
                for (uint32_t x = 0; x < dirtyWidth; ++x) {
                    const uint8_t packed =
                        QuantizeToPalette(rowScratch[x], palette, paletteCount, paletteQuantizeCache);
                    byteRowScratch[x] = packed;
                    // Same proof rule as 16-bit: record exactly what the next
                    // lock expands this index to, so a palette change between
                    // passes reads as application-modified.
                    entry.lastComposite[rowIndex + x] =
                        policy::ExpandPaletteIndex(packed, palette, paletteCount);
                }
                memcpy(row, byteRowScratch.data(), rowBytes);
            }
        }
        wrote = true;
    }

    const HRESULT unlockHr = surface->Unlock(&lockRect);
    if (FAILED(unlockHr)) {
        static std::atomic<int> s_unlockFailLogCount{0};
        if (s_unlockFailLogCount.fetch_add(1, std::memory_order_relaxed) < 4) {
            HookLogImportant("DDraw: Overlay composite could not unlock the presented surface (hr=0x%08lx)",
                             unlockHr);
        }
        RequeueDirectDrawSurfaceWrite(surface);
        return false;
    }

    if (!wrote) {
        static std::atomic<int> s_formatLogCount{0};
        if (s_formatLogCount.fetch_add(1, std::memory_order_relaxed) < 4) {
            if (writableFormat) {
                HookLogImportant(
                    "DDraw: Overlay composite could not stage a %u-pixel row for the presented surface", dirtyWidth);
            } else if (palette8) {
                HookLogImportant("DDraw: Overlay composite cannot write the %u-bit palettized surface (no palette)",
                                 bits);
            } else {
                HookLogImportant("DDraw: Overlay composite cannot write a %u-bit presented surface", bits);
            }
        }
        RequeueDirectDrawSurfaceWrite(surface);
        return false;
    }

    AccumulateMicroseconds(ddraw_hook_g_PresentationDiagnostics.lockMicrosecondsTotal,
                           ddraw_hook_g_PresentationDiagnostics.lockMicrosecondsMax, lockUs);
    if (!preserveNativeOverlayState)
        ClearNativeLegacyD3DOverlayState(surface);
    return true;
}

using Way = ce::ddraw_late_attach::CompositeRoute::Way;

// After Current() has changed.
void ReportCompositeRoute(DDrawCapture::DDrawCompositeState& state, const char* cause, int64_t costUs,
                          int64_t intervalUs) {
    const Way way = state.route.Current();
    // What CE knows about the pixels of these surfaces comes from the blending way only.
    for (auto& entry : state.surfaces)
        entry.valid = false;
    if (way != Way::Panel) {
        const LegacyD3DInternalScope internalScope;
        state.panel.Release();
    }
    HookLogImportant("DDraw: Overlay way -> %s (%s: %lld us of the %lld us between two pictures)",
                     way == Way::Panel   ? "opaque panel, the game's picture is not read"
                     : way == Way::Blend ? "blending, no cheaper way here"
                                         : "off: every way costs this game too much. Restart the game for the overlay "
                                           "drawn by its own Direct3D 7 device",
                     cause, static_cast<long long>(costUs), static_cast<long long>(intervalUs));
}

void ObserveCompositeCost(DDrawCapture::DDrawCompositeState& state, int64_t costUs, int64_t nowUs) {
    const int64_t intervalUs = state.lastPictureUs > 0 ? nowUs - state.lastPictureUs : 0;
    state.lastPictureUs = nowUs;
    if (state.route.Observe(costUs, intervalUs))
        ReportCompositeRoute(state, "it waits for the GPU", costUs, intervalUs);
}

}  // namespace


bool DDrawCapture::CompositeOverlaySprite(IDirectDrawSurface7* surface, const Rect& overlayBounds, PresentKind kind,
                                          bool haveChangedRect, const Rect& changedRect,
                                          bool repairExistingNative) {
    std::lock_guard<std::recursive_mutex> captureLock(captureMutex);
    if (!surface || overlayBounds.IsEmpty() || !g_OverlayAdapter.IsInitialized())
        return false;
    if (!compositeState)
        compositeState = new DDrawCompositeState();
    auto& state = *compositeState;
    state.route.Configure(ce::ddraw_late_attach::UsesWrapper(), ce::ddraw_late_attach::AttachedLate());
    if (state.route.Current() == Way::Off && !repairExistingNative)
        return false;

    RegisterDirectDrawCompositeSurface(surface);
    const uintptr_t identity = DirectDrawObjectIdentity(surface);
    if (!identity)
        return false;

    // Grow the tracked rectangle to the previous one so a shrinking overlay
    // repaints the strip it vacated, then align it on the same 64-pixel grid the
    // composite cache always used.
    Rect alignedOverlay = {};
    if (!policy::AlignCompositeRegion(overlayBounds, width, height, kCompositeRegionAlignment,
                                      alignedOverlay)) {
        return false;
    }
    bool havePreviousRegion = false;
    Rect previousRegion = {};
    DDrawCompositeState::SurfaceState* entry = AcquireSurfaceState(state, identity);
    if (!entry)
        return false;
    havePreviousRegion = !entry->region.IsEmpty();
    previousRegion = entry->region;

    const Rect writeRegion =
        havePreviousRegion ? policy::ExpandToPreviousComposite(alignedOverlay, true, previousRegion) : alignedOverlay;
    const uint32_t regionWidth = static_cast<uint32_t>(writeRegion.right - writeRegion.left);
    const uint32_t regionHeight = static_cast<uint32_t>(writeRegion.bottom - writeRegion.top);
    const size_t pixelCount = static_cast<size_t>(regionWidth) * regionHeight;
    if (regionWidth == 0 || regionHeight == 0)
        return false;

    const bool regionChanged = !havePreviousRegion || previousRegion.left != writeRegion.left ||
                               previousRegion.top != writeRegion.top || previousRegion.right != writeRegion.right ||
                               previousRegion.bottom != writeRegion.bottom;
    if (regionChanged) {
        // Preserve the proof for the old sub-rectangle. Clearing it while the
        // old composite is still in the surface makes CE mistake its own pixels
        // for application output and blend the overlay over itself.
        ResizeSurfaceState(*entry, writeRegion);
        // A target change forces the next cache update through a full rebuild.
        state.spriteCache.target = {};
        state.spriteCache.hasFrame = false;
    }
    if (entry->backdrop.size() != pixelCount)
        entry->backdrop.assign(pixelCount, 0u);
    if (entry->lastComposite.size() != pixelCount)
        entry->lastComposite.assign(pixelCount, 0u);

    ce::overlay_cpu_raster::Target target;
    target.left = writeRegion.left;
    target.top = writeRegion.top;
    // NOLINTNEXTLINE(bugprone-narrowing-conversions) - intentional narrowing; value is range-bounded by the surrounding API/geometry contract
    target.width = static_cast<int>(regionWidth);
    // NOLINTNEXTLINE(bugprone-narrowing-conversions) - intentional narrowing; value is range-bounded by the surrounding API/geometry contract
    target.height = static_cast<int>(regionHeight);

    ce::overlay_cpu_raster::RasterStats rasterStats;
    ce::overlay_cpu_raster::PixelRect changedSprite;
    const int64_t rasterStartUs = PerfLogger::GetQpcUs();
    const bool haveSprite = g_OverlayAdapter.RenderRasterCache(state.spriteCache, target, rasterStats, changedSprite);
    const int64_t rasterUs = PerfLogger::GetQpcUs() - rasterStartUs;
    if (!haveSprite) {
        ddraw_hook_g_PresentationDiagnostics.compositeNoGeometry.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    auto& diagnostics = ddraw_hook_g_PresentationDiagnostics;
    AccumulateMicroseconds(diagnostics.rasterMicrosecondsTotal, diagnostics.rasterMicrosecondsMax, rasterUs);
    diagnostics.rasterPasses.fetch_add(1, std::memory_order_relaxed);
    diagnostics.spriteRasterizations.fetch_add(rasterStats.fullRasters + rasterStats.dirtyRasters,
                                                std::memory_order_relaxed);
    diagnostics.spriteFullRasters.fetch_add(rasterStats.fullRasters, std::memory_order_relaxed);
    if (rasterStats.dirtyRasters)
        diagnostics.spriteIncrementalUpdates.fetch_add(1, std::memory_order_relaxed);
    diagnostics.spriteReuses.fetch_add(rasterStats.spriteReuses, std::memory_order_relaxed);

    // A partial update of what is already on the screen stays with blending: its panel could not be taken away again
    // where the game never draws.
    const bool wholePicture = kind != PresentKind::DirectScanout && !repairExistingNative;
    if (wholePicture && state.route.Current() == Way::Panel) {
        const int64_t panelStartUs = PerfLogger::GetQpcUs();
        bool drawn = false;
        {
            const LegacyD3DInternalScope internalScope;
            drawn = state.panel.Draw(
                surface, writeRegion, state.spriteCache.composed, !changedSprite.IsEmpty(),
                {ddraw_hook_oDDSurface7Lock, ddraw_hook_oDDSurface7Unlock, ddraw_hook_oDDSurface7Blt});
        }
        const int64_t nowUs = PerfLogger::GetQpcUs();
        entry->valid = false;
        ClearDirectDrawSurfaceWrites(surface);
        if (drawn) {
            AccumulateMicroseconds(diagnostics.writeMicrosecondsTotal, diagnostics.writeMicrosecondsMax,
                                   nowUs - panelStartUs);
            diagnostics.surfaceWritePasses.fetch_add(1, std::memory_order_relaxed);
            diagnostics.compositeSucceeded.fetch_add(1, std::memory_order_relaxed);
            ClearNativeLegacyD3DOverlayState(surface);
            ObserveCompositeCost(state, nowUs - panelStartUs, nowUs);
            return true;
        }
        diagnostics.compositeWriteFailed.fetch_add(1, std::memory_order_relaxed);
        if (state.route.PanelFailed())
            ReportCompositeRoute(state, "the panel was refused", nowUs - panelStartUs, 0);
        return false;
    }

    Rect spriteDirty = {};
    if (!changedSprite.IsEmpty()) {
        spriteDirty.left = writeRegion.left + changedSprite.left;
        spriteDirty.top = writeRegion.top + changedSprite.top;
        spriteDirty.right = writeRegion.left + changedSprite.right;
        spriteDirty.bottom = writeRegion.top + changedSprite.bottom;
    }

    // A flip or a blit publishes an image the application has just produced, so
    // the whole region has to be read. A direct-scanout write uses the precise
    // mark the matching hook recorded.
    bool applicationWholeRegion =
        !repairExistingNative && (kind != PresentKind::DirectScanout || !entry->valid);
    Rect applicationWrites = {};
    if (repairExistingNative) {
        // The application write replaced these pixels of an otherwise-current
        // native overlay. Repaint exactly those pixels; rasterizing or blending
        // outside them would apply the translucent overlay a second time.
        if (haveChangedRect)
            applicationWrites = policy::IntersectRect(changedRect, writeRegion);
    } else if (!applicationWholeRegion) {
        if (haveChangedRect)
            applicationWrites = policy::IntersectRect(changedRect, writeRegion);
        policy::Rect consumed = {};
        switch (ConsumeDirectDrawSurfaceWrites(surface, consumed)) {
            case DirectDrawWriteRegion::Whole:
                applicationWholeRegion = true;
                break;
            case DirectDrawWriteRegion::Partial:
                applicationWrites =
                    policy::UnionRect(applicationWrites, policy::IntersectRect(consumed, writeRegion));
                break;
            case DirectDrawWriteRegion::None:
                break;
        }
    }

    Rect dirty = repairExistingNative ? applicationWrites : spriteDirty;
    if (!repairExistingNative && applicationWholeRegion) {
        dirty = writeRegion;
        ClearDirectDrawSurfaceWrites(surface);
    } else if (!repairExistingNative) {
        dirty = policy::UnionRect(dirty, applicationWrites);
    }
    dirty = policy::IntersectRect(dirty, writeRegion);
    if (dirty.IsEmpty()) {
        diagnostics.compositesSkippedClean.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    const bool fullRegionWrite = dirty.left == writeRegion.left && dirty.top == writeRegion.top &&
                                 dirty.right == writeRegion.right && dirty.bottom == writeRegion.bottom;
    if (fullRegionWrite)
        diagnostics.compositeFullWrites.fetch_add(1, std::memory_order_relaxed);
    else
        diagnostics.compositePartialWrites.fetch_add(1, std::memory_order_relaxed);

    static uint32_t compositeCount = 0;
    ++compositeCount;
    if (regionChanged) {
        HookLogImportant("DDraw: Overlay composite region resized to %ux%u at (%d,%d)", regionWidth, regionHeight,
                         writeRegion.left, writeRegion.top);
    }

    const int64_t writeStartUs = PerfLogger::GetQpcUs();
    const bool wrote = WriteCompositeRegion(*entry, surface, writeRegion, dirty, state.spriteCache.composed, false,
                                            repairExistingNative, state.rowScratch, state.packedRowScratch,
                                            state.byteRowScratch, state.paletteQuantizeCache);
    const int64_t writeUs = PerfLogger::GetQpcUs() - writeStartUs;
    if (!wrote) {
        diagnostics.compositeWriteFailed.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    AccumulateMicroseconds(diagnostics.writeMicrosecondsTotal, diagnostics.writeMicrosecondsMax, writeUs);
    diagnostics.surfaceWritePasses.fetch_add(1, std::memory_order_relaxed);
    if (!repairExistingNative)
        entry->valid = true;
    if (wholePicture)
        ObserveCompositeCost(state, writeUs, writeStartUs + writeUs);
    diagnostics.compositeSucceeded.fetch_add(1, std::memory_order_relaxed);
    if (compositeCount <= 4 || (compositeCount % 600) == 0) {
        HookLogImportant("DDraw: Overlay composited into the presented surface (surface=%p region=%ux%u at %d,%d "
                         "dirty=%dx%d frame=%ux%u count=%u)",
                         surface, regionWidth, regionHeight, writeRegion.left, writeRegion.top,
                         dirty.right - dirty.left, dirty.bottom - dirty.top, width, height, compositeCount);
    }
    return true;
}

bool DDrawCapture::RestoreCompositeRegion(IDirectDrawSurface7* surface) {
    std::lock_guard<std::recursive_mutex> captureLock(captureMutex);
    if (!surface || !compositeState)
        return false;
    DDrawCompositeState::SurfaceState* entry =
        FindSurfaceState(*compositeState, DirectDrawObjectIdentity(surface));
    if (!entry || !entry->valid || entry->region.IsEmpty())
        return false;

    // Remove the overlay everywhere CE wrote it. Where the application has
    // drawn since, its pixels win; where it has not, the saved backdrop does.
    const Rect& region = entry->region;
    ddraw_hook_g_PresentationDiagnostics.compositeFullWrites.fetch_add(1, std::memory_order_relaxed);
    const int64_t writeStartUs = PerfLogger::GetQpcUs();
    const bool wrote = WriteCompositeRegion(*entry, surface, region, region, std::vector<uint32_t>(), true, false,
                                            compositeState->rowScratch, compositeState->packedRowScratch,
                                            compositeState->byteRowScratch, compositeState->paletteQuantizeCache);
    if (!wrote)
        return false;
    AccumulateMicroseconds(ddraw_hook_g_PresentationDiagnostics.writeMicrosecondsTotal,
                           ddraw_hook_g_PresentationDiagnostics.writeMicrosecondsMax, PerfLogger::GetQpcUs() -
                                                                                      writeStartUs);
    ddraw_hook_g_PresentationDiagnostics.surfaceWritePasses.fetch_add(1, std::memory_order_relaxed);
    HookLogImportant("DDraw: Overlay removed from surface=%p region=%dx%d at (%d,%d)", surface,
                     region.right - region.left, region.bottom - region.top, region.left, region.top);
    entry->valid = false;
    ClearDirectDrawSurfaceWrites(surface);
    return true;
}

void DDrawCapture::PublishCompositeState(IUnknown* source, IUnknown* destination, bool flipSwapsSurfaceMemory) {
    std::lock_guard<std::recursive_mutex> captureLock(captureMutex);
    if (!source || !destination || !compositeState)
        return;
    const uintptr_t sourceIdentity = DirectDrawObjectIdentity(source);
    const uintptr_t destinationIdentity = DirectDrawObjectIdentity(destination);
    if (!sourceIdentity || !destinationIdentity || sourceIdentity == destinationIdentity)
        return;

    auto& state = *compositeState;
    DDrawCompositeState::SurfaceState* sourceState = AcquireSurfaceState(state, sourceIdentity);
    AcquireSurfaceState(state, destinationIdentity);
    // Acquiring the second entry can append to the vector, so resolve both
    // pointers again even though its reserved capacity normally keeps them stable.
    sourceState = FindSurfaceState(state, sourceIdentity);
    DDrawCompositeState::SurfaceState* destinationState = FindSurfaceState(state, destinationIdentity);
    if (!sourceState || !destinationState)
        return;

    if (flipSwapsSurfaceMemory) {
        std::swap(sourceState->region, destinationState->region);
        std::swap(sourceState->backdrop, destinationState->backdrop);
        std::swap(sourceState->lastComposite, destinationState->lastComposite);
        std::swap(sourceState->valid, destinationState->valid);
    } else {
        destinationState->region = sourceState->region;
        destinationState->backdrop = sourceState->backdrop;
        destinationState->lastComposite = sourceState->lastComposite;
        destinationState->valid = sourceState->valid;
    }
    sourceState->lastUse = ++state.useCounter;
    destinationState->lastUse = ++state.useCounter;
    ClearDirectDrawSurfaceWrites(source);
    ClearDirectDrawSurfaceWrites(destination);
}

void DDrawCapture::ReleaseCompositeRegionResources() {
    std::lock_guard<std::recursive_mutex> captureLock(captureMutex);
    if (!compositeState)
        return;
    compositeState->spriteCache = {};
    compositeState->spriteCache.composed.shrink_to_fit();
    compositeState->rowScratch.clear();
    compositeState->rowScratch.shrink_to_fit();
    compositeState->packedRowScratch.clear();
    compositeState->packedRowScratch.shrink_to_fit();
    compositeState->byteRowScratch.clear();
    compositeState->byteRowScratch.shrink_to_fit();
    compositeState->paletteQuantizeCache.clear();
    compositeState->surfaces.clear();
    compositeState->surfaces.shrink_to_fit();
    compositeState->lastPictureUs = 0;
    const LegacyD3DInternalScope internalScope;
    compositeState->panel.Release();
}
