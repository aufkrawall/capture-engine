#pragma once

#include <intrin.h>  // for _mm_pause
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>  // for memcpy in seqlock helpers
#include <type_traits>

#include "common/platform/build_identity.h"

#ifndef MAX_PATH
#define MAX_PATH 260
#endif

#include "shared_memory_layout.h"

// Compile-time ABI signature, ring-window validation, and mapping helpers.

#pragma pack(push, 8)

constexpr uint32_t MixSharedMemoryAbiValue(uint32_t hash, uint64_t value) {
    for (unsigned byte = 0; byte < sizeof(value); ++byte) {
        hash ^= static_cast<uint8_t>(value >> (byte * 8));
        hash *= 16777619u;
    }
    return hash;
}

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
#endif
constexpr uint32_t ComputeSharedMemoryAbiSignature() {
    uint32_t hash = 2166136261u;
    hash = MixSharedMemoryAbiValue(hash, SHARED_MEMORY_VERSION);
    hash = MixSharedMemoryAbiValue(hash, sizeof(SharedMemoryLayout));
    hash = MixSharedMemoryAbiValue(hash, alignof(SharedMemoryLayout));
    hash = MixSharedMemoryAbiValue(hash, sizeof(ShmemBuffer));
    hash = MixSharedMemoryAbiValue(hash, offsetof(ShmemBuffer, geometry));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedMemoryLayout, overlayConfig));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedMemoryLayout, graphicsConfig));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedMemoryLayout, logFilePath));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedMemoryLayout, runtimeState));
    hash = MixSharedMemoryAbiValue(hash, sizeof(PresentedColorReports));
    hash = MixSharedMemoryAbiValue(hash, sizeof(CaptureState));
    hash = MixSharedMemoryAbiValue(hash, offsetof(CaptureState, recordingHealthFlags));
    hash = MixSharedMemoryAbiValue(hash, offsetof(CaptureState, mediaEndedRecording));
    hash = MixSharedMemoryAbiValue(hash, offsetof(CaptureState, screenGrabTargetSequence));
    hash = MixSharedMemoryAbiValue(hash, offsetof(CaptureState, screenshotTargetPid));
    hash = MixSharedMemoryAbiValue(hash, offsetof(CaptureState, screenshotTargetAttachment));
    hash = MixSharedMemoryAbiValue(hash, offsetof(CaptureState, inheritedRendererClaim));
    hash = MixSharedMemoryAbiValue(hash, offsetof(CaptureState, vulkanLayerClaim));
    hash = MixSharedMemoryAbiValue(hash, offsetof(CaptureState, vulkanOverlayClaim));
    hash = MixSharedMemoryAbiValue(hash, offsetof(CaptureState, vulkanPresentPublication));
    hash = MixSharedMemoryAbiValue(hash, offsetof(CaptureState, vulkanRendererClaims));
    hash = MixSharedMemoryAbiValue(hash, offsetof(CaptureState, recordingAudioWarnings));
    hash = MixSharedMemoryAbiValue(hash, offsetof(CaptureState, gpuSchedulingStuck));
    hash = MixSharedMemoryAbiValue(hash, offsetof(CaptureState, repairNoticeExpiry));
    hash = MixSharedMemoryAbiValue(hash, offsetof(CaptureState, replaySaveSeq));
    hash = MixSharedMemoryAbiValue(hash, offsetof(CaptureState, replaySavedPath));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedMemoryLayout, systemMetrics));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedMemoryLayout, displayTiming));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedMemoryLayout, dlssState));
    hash = MixSharedMemoryAbiValue(hash, sizeof(SharedMemoryLayout::DLSSState));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedMemoryLayout::DLSSState, fgPublication));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedMemoryLayout, runtimeOverrideStatus));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedGraphicsConfig, keepColorCalibration));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedGraphicsConfig, ngxOtaMode));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedGraphicsConfig, ngxLogLevel));
    // The inner struct sizes and the late field offsets close the
    // padding-shaped holes the values above cannot see: SHARED_MEMORY_VERSION
    // 60 added the DLSS FG driver-settings fields INTO existing tail padding
    // with sizeof(SharedGraphicsConfig) unchanged, and only a MANUAL version
    // bump caught that. Mixing these in means a future field added into
    // padding (or one that reshuffles the sharpen / DLSS FG blocks) moves the
    // signature too, so a forgotten SHARED_MEMORY_VERSION bump fails closed at
    // discovery and shared-memory validation instead of silently misreading
    // across builds.
    hash = MixSharedMemoryAbiValue(hash, sizeof(SharedGraphicsConfig));
    hash = MixSharedMemoryAbiValue(hash, sizeof(OverlayConfig));
    hash = MixSharedMemoryAbiValue(hash, offsetof(OverlayConfig, warnNotRecording));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedGraphicsConfig, dlssFGMode));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedGraphicsConfig, dlssFGFixedCount));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedGraphicsConfig, dlssFGDynamicMax));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedGraphicsConfig, dlssFGTargetFps));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedGraphicsConfig, sharpenMode));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedGraphicsConfig, sharpenColorSpace));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedGraphicsConfig, postProcessDisplayGamma));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedGraphicsConfig, postProcessGammaSource));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedGraphicsConfig, sharpenStrength));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedGraphicsConfig, sharpenIntensity));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedGraphicsConfig, mipBiasMin));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedGraphicsConfig, mipBiasMax));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedMemoryLayout, encoderTextures));
    hash = MixSharedMemoryAbiValue(hash, sizeof(EncoderTextures));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedMemoryLayout, frameRing));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedMemoryLayout, logs));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedMemoryLayout, configVersion));
    hash = MixSharedMemoryAbiValue(hash, sizeof(SharedMemoryLayout::SharedSystemMetrics));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedMemoryLayout::SharedSystemMetrics, publicationSequence));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedMemoryLayout::SharedSystemMetrics, vramTotal));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedMemoryLayout::SharedSystemMetrics, maxCoreLoad));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedMemoryLayout::SharedSystemMetrics, cpuTemperatureC));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedMemoryLayout::SharedSystemMetrics, gpuTemperatureC));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedMemoryLayout::SharedSystemMetrics, cpuPackagePowerW));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedMemoryLayout::SharedSystemMetrics, gpuPackagePowerW));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedMemoryLayout::SharedSystemMetrics, gpuFanRpm));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedMemoryLayout::SharedSystemMetrics, cpuMaxCoreClockMhz));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedMemoryLayout::SharedSystemMetrics, gpuHotspotTemperatureC));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedMemoryLayout::SharedSystemMetrics, gpuMemoryTemperatureC));
    hash = MixSharedMemoryAbiValue(hash, sizeof(SharedDisplayTiming));
    hash = MixSharedMemoryAbiValue(hash, sizeof(DisplayTimingSample));
    hash = MixSharedMemoryAbiValue(hash, offsetof(DisplayTimingSample, presentStartTimeUs));
    hash = MixSharedMemoryAbiValue(hash, offsetof(DisplayTimingSample, graphTimeUs));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedDisplayTiming, writeSequence));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedDisplayTiming, publicationGeneration));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedDisplayTiming, sourcePid));
    hash = MixSharedMemoryAbiValue(hash, sizeof(DisplayInputRetrievalSample));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedDisplayTiming, inputSamples));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedDisplayTiming, inputWriteSequence));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedDisplayTiming, refreshPeriodUs));
    hash = MixSharedMemoryAbiValue(hash, sizeof(DisplayTimingMilestones));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedDisplayTiming, milestones));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedDisplayTiming, rendererOutput));
    hash = MixSharedMemoryAbiValue(hash, sizeof(FrameRingBuffer));
    hash = MixSharedMemoryAbiValue(hash, sizeof(FrameSlot));
    hash = MixSharedMemoryAbiValue(hash, offsetof(FrameSlot, timestamp));
    hash = MixSharedMemoryAbiValue(hash, offsetof(FrameSlot, displayTimingSequence));
    hash = MixSharedMemoryAbiValue(hash, offsetof(FrameSlot, captureFlags));
    hash = MixSharedMemoryAbiValue(hash, offsetof(FrameSlot, monitor));
    hash = MixSharedMemoryAbiValue(hash, offsetof(FrameSlot, displayTimingGeneration));
    hash = MixSharedMemoryAbiValue(hash, offsetof(FrameSlot, transportGeneration));
    hash = MixSharedMemoryAbiValue(hash, offsetof(FrameSlot, geometry));
    hash = MixSharedMemoryAbiValue(hash, offsetof(FrameSlot, valid));
    hash = MixSharedMemoryAbiValue(hash, offsetof(FrameSlot, sourceAttachment));
    hash = MixSharedMemoryAbiValue(hash, offsetof(FrameSlot, consumerPid));
    hash = MixSharedMemoryAbiValue(hash, offsetof(FrameRingBuffer, writeIndex));
    hash = MixSharedMemoryAbiValue(hash, offsetof(FrameRingBuffer, writerPid));
    hash = MixSharedMemoryAbiValue(hash, offsetof(FrameRingBuffer, readIndex));
    hash = MixSharedMemoryAbiValue(hash, offsetof(FrameRingBuffer, ingestIndex));
    hash = MixSharedMemoryAbiValue(hash, sizeof(SharedMemoryLayout::LogBuffer));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedMemoryLayout::LogBuffer, writeIndex));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedMemoryLayout::LogBuffer, readIndex));
    // DiscoveryInfo is read across the build boundary by a resident Vulkan layer,
    // so its layout is part of the compatibility contract: a reader that trusts
    // this signature then parses the policy generation and logsPath at these offsets.
    hash = MixSharedMemoryAbiValue(hash, sizeof(DiscoveryInfo));
    hash = MixSharedMemoryAbiValue(hash, offsetof(DiscoveryInfo, selectorPolicyGeneration));
    hash = MixSharedMemoryAbiValue(hash, offsetof(DiscoveryInfo, logsPath));
    hash = MixSharedMemoryAbiValue(hash, offsetof(DiscoveryInfo, profileTargetPid));
    hash = MixSharedMemoryAbiValue(hash, sizeof(SharedMemoryLayout::SharedBenchmarkState));
    hash = MixSharedMemoryAbiValue(hash, offsetof(SharedMemoryLayout, benchmark));
    return hash;
}
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

static constexpr uint32_t SHARED_MEMORY_ABI_SIGNATURE = ComputeSharedMemoryAbiSignature();

inline bool IsFrameRingWindowValid(uint32_t writeIndex, uint32_t readIndex) {
    return static_cast<uint32_t>(writeIndex - readIndex) <= static_cast<uint32_t>(FRAME_RING_SIZE);
}

// Generate unique Shmem mapping name
inline void GenerateShmemName(wchar_t* outName, size_t maxLen, uint32_t pid) {
    swprintf(outName, maxLen, CE_SESSION_NAMESPACE L"SHM_%08X", pid);
}

// ============================================================================
// Static Assertions for ABI Safety
// ============================================================================

// NOTE: FrameSlot contains std::atomic<uint32_t> valid, which makes it
// non-trivially copyable. However, this is safe for IPC because:
// 1. We use memory-mapped files, not memcpy
// 2. Atomics work across process boundaries with shared memory
// 3. The atomic provides the necessary synchronization
// NOTE: Structures containing std::atomic are not trivially copyable but are
// safe for IPC because we use memory-mapped files, not memcpy, and atomics work
// across process boundaries
// static_assert(std::is_trivially_copyable_v<FrameSlot>,
//     "FrameSlot must be trivially copyable for IPC");
static_assert(std::is_trivially_copyable_v<OverlayConfig>, "OverlayConfig must be trivially copyable for IPC");
static_assert(std::is_trivially_copyable_v<SharedGraphicsConfig>,
              "SharedGraphicsConfig must be trivially copyable for IPC");
// DiscoveryInfo contains atomics for thread-safe access - not trivially
// copyable but safe for shared memory

// Ensure proper alignment for atomics
static_assert(alignof(FrameRingBuffer) >= 8, "FrameRingBuffer must be 8-byte aligned for atomic operations");
static_assert(alignof(CaptureState) >= 8, "CaptureState must be 8-byte aligned for atomic operations");

// Ensure ring buffer size is power of 2 for efficient modulo
static_assert((FRAME_RING_SIZE & (FRAME_RING_SIZE - 1)) == 0, "FRAME_RING_SIZE must be power of 2");

// Ensure FrameSlot is properly sized for cache efficiency
static_assert(sizeof(FrameSlot) == 88, "FrameSlot should be 88 bytes - update if struct changes");

// Validate shared memory header is at offset 0
// Note: offsetof is technically UB for non-standard-layout types (like those with atomics),
// but works in practice on MSVC/Clang for our specific layout. We use a macro to suppress the warning.
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
#endif
static_assert(offsetof(SharedMemoryLayout, magic) == 0, "magic must be at offset 0 for version validation");
static_assert(offsetof(SharedMemoryLayout, version) == 4, "version must be at offset 4");
static_assert(offsetof(SharedMemoryLayout, structSize) == 8, "structSize must be at offset 8");
static_assert(offsetof(SharedMemoryLayout, abiSignature) == 12, "abiSignature must be at offset 12");
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

// Helper function to validate shared memory on connect
// Uses atomic loads for thread-safe validation
inline bool ValidateSharedMemory(const SharedMemoryLayout* shm) {
    if (!shm)
        return false;
    // Use atomic loads through accessor methods
    if (shm->GetMagic() != SHARED_MEMORY_MAGIC)
        return false;
    if (shm->GetVersion() != SHARED_MEMORY_VERSION)
        return false;
    if (shm->structSize.load(std::memory_order_acquire) != sizeof(SharedMemoryLayout)) {
        return false;
    }
    if (shm->abiSignature.load(std::memory_order_acquire) != SHARED_MEMORY_ABI_SIGNATURE) {
        return false;
    }
    return true;
}

// Compatibility gate for the discovery mapping.
//
// This is judged on the compiled layout fingerprint, never on build identity.
// The resident Vulkan layer is deliberately allowed to outlive its host and be
// re-attached by a later CaptureEngine process, so requiring an exact build
// match here silently strands it: it cannot read the whitelist, cannot reach the
// host, and cannot even resolve a logs path to say why. That is what made Vulkan
// late injection fail with no diagnostic whenever CaptureEngine was rebuilt or
// updated while a Vulkan title was running (session logs/20260818_231619).
//
// Because the signature covers DiscoveryInfo's own layout as well as the shared
// memory layout, a reader that accepts it may safely parse the rest of the
// struct. Any semantic change to fields this struct carries must therefore bump
// SHARED_MEMORY_VERSION (which also renames the mappings), not rely on the build
// number to keep builds apart.
inline bool ValidateDiscoveryInfo(const DiscoveryInfo* discovery) {
    return discovery && discovery->GetMagic() == DISCOVERY_MAGIC &&
           discovery->GetAbiSignature() == SHARED_MEMORY_ABI_SIGNATURE;
}

#pragma pack(pop)
