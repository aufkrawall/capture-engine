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

#include "capture_state.h"
#include "presented_color_reports.h"

// Frame slots, the frame ring buffer, and the shared staging buffer.

#pragma pack(push, 8)

enum SharedFrameCaptureFlags : uint32_t {
    SHARED_FRAME_CAPTURE_NONE = 0,
    SHARED_FRAME_CAPTURE_FINAL_PRESENTED_OUTPUT = 1u << 0,
    SHARED_FRAME_CAPTURE_DISPLAY_TIMING_WATERMARK = 1u << 1,
    SHARED_FRAME_CAPTURE_DISPLAY_TIMING_RESOLVED = 1u << 2,
    // What the process presented when it published the frame (PresentedColor::Hdr, PresentedColor::UndeclaredScRgb).
    SHARED_FRAME_CAPTURE_PRESENTED_HDR = 1u << 3,
    SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED_SCRGB = 1u << 4,
    // It may hold HDR10 pixels and nobody knows (PresentedColor::Undeclared).
    SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED = 1u << 5,
};

// The flag of a frame that was presented as `color`.
inline uint32_t PresentedColorCaptureFlagOf(PresentedColor color) {
    switch (color) {
        case PresentedColor::Hdr:
            return SHARED_FRAME_CAPTURE_PRESENTED_HDR;
        case PresentedColor::UndeclaredScRgb:
            return SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED_SCRGB;
        case PresentedColor::Undeclared:
            return SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED;
        default:
            return SHARED_FRAME_CAPTURE_NONE;
    }
}

// Whether a frame with these flags is HDR, given what the display its process is on shows (PresentsHdrOn).
inline bool FramePresentsHdrOn(uint32_t captureFlags, bool displayIsHdr) {
    return (captureFlags & SHARED_FRAME_CAPTURE_PRESENTED_HDR) != 0 ||
           (displayIsHdr && (captureFlags & SHARED_FRAME_CAPTURE_PRESENTED_UNDECLARED_SCRGB) != 0);
}

// What a frame was presented as. It is told when the frame is copied: until media looks at it the game can have moved its
// window to another display, or made another swapchain.
struct FrameColorStamp {
    uint32_t flag = SHARED_FRAME_CAPTURE_NONE;  // PresentedColorCaptureFlagOf()
    // The display its window was on (HMONITOR, 32 significant bits), for a frame whose colours depend on that; 0: not known.
    uint32_t monitor = 0;
};

struct FrameCaptureMetadata {
    int64_t timestampQpc = 0;
    uint64_t displayTimingSequence = 0;
    uint32_t displayTimingGeneration = 0;
    uint32_t captureFlags = SHARED_FRAME_CAPTURE_NONE;
};

// What the shared texture of a frame is, and where. It belongs to the frame: the fields of the same meaning in
// SharedMemoryLayout are those of the textures published last.
struct FrameGeometry {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t format = 0;  // DXGI_FORMAT
    int32_t adapterLuidLow = 0;
    int32_t adapterLuidHigh = 0;
};

struct alignas(8) FrameSlot {
    uint64_t fenceValue;                  // GPU fence value for synchronization
    int64_t timestamp;                    // QPC timestamp (ticks, not ms - use QPCToMs for conversion)
    uint64_t displayTimingSequence;       // SharedDisplayTiming publication watermark
    uint32_t frameIndex;                  // Sequential frame number from hook
    int32_t textureIndex;                 // Index of shared texture (0..SHARED_TEXTURE_SLOT_COUNT-1)
    uint32_t sourcePid;                   // Source process ID (required for OpenProcess/DuplicateHandle)
    uint32_t captureFlags;                // SharedFrameCaptureFlags
    uint32_t monitor;                     // FrameColorStamp::monitor
    uint32_t displayTimingGeneration;     // Low 32 bits of the publication generation
    uint32_t transportGeneration;         // Low 32 bits of the shared transport generation
    FrameGeometry geometry;
    std::atomic<uint32_t> valid{0};       // 1 if slot has unread data, 0 if empty/consumed
    uint32_t sourceAttachment = 0;        // Session attachment at publication, also for a split renderer
    // The process that took the slot; 0: nobody has yet. Take and Skip stamp it before ingestion moves past the slot,
    // and a discard stamps the slots it returns before it moves ingestion past them, so a slot behind ingestIndex
    // that a live run still holds always names its owner. A valid slot without a name is left over from a run that
    // ended between taking the name off and returning the slot, and the ended-consumer scan returns it. A returned
    // slot keeps the name until the slot is reused or a discard stamps its own process's name on it; only a valid
    // slot holds anything (ReleaseSlotsOfEndedConsumers).
    std::atomic<uint32_t> consumerPid{0};
};

// Ring buffer for frame metadata (lock-free SPSC)
// This struct lives inside SharedMemoryLayout (cross-process shared memory) and
// therefore has a fixed binary layout. It cannot use LockFreeRingBuffer<T> from
// ring_buffer.h, which is a heap-allocated in-process template. Both serve SPSC
// use cases but have fundamentally different ownership and layout requirements.
// Uses std::atomic for proper memory ordering across threads/processes.
// Cache line padding prevents false sharing between producer/consumer indices.
struct FrameRingBuffer {
    FrameSlot slots[FRAME_RING_SIZE]{};  // Default-initialize all slots

    // Producer index - isolated on its own cache line
    alignas(64) std::atomic<uint32_t> writeIndex{0};  // Next slot to write (hook/producer)
    // The process writing a slot right now. Producers change with the session's source, and the outgoing one can still
    // be at it when the next one begins.
    std::atomic<uint32_t> writerPid{0};

    // Lease acknowledgement index - isolated on its own cache line. This can
    // intentionally trail ingestion while queued frames still reference the
    // producer textures.
    alignas(64) std::atomic<uint32_t> readIndex{0};

    // Metadata ingestion index - the next slot the media ingest thread has not
    // observed yet. Producers use this only for empty->nonempty event
    // coalescing; texture/ring reuse remains governed by readIndex.
    alignas(64) std::atomic<uint32_t> ingestIndex{0};

    // Dropped frame counter - can share with readIndex (both consumer-side)
    std::atomic<uint32_t> droppedFrames{0};  // Frames dropped due to buffer full

    // Helper methods for safe atomic access
    uint32_t load_write_index_acquire() const {
        return writeIndex.load(std::memory_order_acquire);
    }
    uint32_t load_read_index_acquire() const {
        return readIndex.load(std::memory_order_acquire);
    }
    uint32_t load_ingest_index_acquire() const {
        return ingestIndex.load(std::memory_order_acquire);
    }
    uint32_t load_write_index_relaxed() const {
        return writeIndex.load(std::memory_order_relaxed);
    }
    uint32_t load_read_index_relaxed() const {
        return readIndex.load(std::memory_order_relaxed);
    }

    bool TryBeginWrite(uint32_t pid) {
        uint32_t nobody = 0;
        return pid != 0 && writerPid.compare_exchange_strong(nobody, pid, std::memory_order_acquire);
    }
    void EndWrite() {
        writerPid.store(0, std::memory_order_release);
    }
    // A process terminated while it wrote a slot, which it had not published.
    template <typename IsAlive>
    void RetireEndedWriter(IsAlive&& isAlive) {
        uint32_t writer = writerPid.load(std::memory_order_acquire);
        if (writer != 0 && !isAlive(writer))
            writerPid.compare_exchange_strong(writer, 0, std::memory_order_acq_rel);
    }

    void store_write_index_release(uint32_t idx) {
        writeIndex.store(idx, std::memory_order_release);
    }
    void store_read_index_release(uint32_t idx) {
        readIndex.store(idx, std::memory_order_release);
    }
    void store_ingest_index_release(uint32_t idx) {
        ingestIndex.store(idx, std::memory_order_release);
    }
};

// D3D9 Shmem Fallback Buffer
// Used when shared handles are not available (e.g. legacy D3D9 on Win11)
// Moving to separate shared memory to reduce 32-bit address space consumption
//
// OPTIMIZATION: For 32-bit builds, MAX dimensions are reduced to 2560x1440
// (25MB total vs 66MB) to conserve limited address space. Full 4K support
// remains available in 64-bit builds.
struct ShmemBuffer {
    static const int SLOT_COUNT = 2;

    // Metadata at the beginning to ensure consistent ABI between 32-bit and 64-bit
    std::atomic<int> writeSlot{0};
    std::atomic<bool> slotReady[SLOT_COUNT];
    struct Geometry {
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t pitch = 0;
    };
    Geometry geometry[SLOT_COUNT]{};
    uint32_t max_width{0};
    uint32_t max_height{0};
    uint32_t slot_size{0};  // Size of one slot in bytes

    ShmemBuffer() {
        writeSlot.store(0);
        for (int i = 0; i < SLOT_COUNT; ++i) {
            slotReady[i].store(false);
        }
    }

    // Helper methods
    void mark_ready(int slot) {
        if (slot >= 0 && slot < SLOT_COUNT) {
            slotReady[slot].store(true, std::memory_order_release);
        }
    }

    bool check_ready(int slot) const {
        if (slot >= 0 && slot < SLOT_COUNT) {
            return slotReady[slot].load(std::memory_order_acquire);
        }
        return false;
    }

    // The frame-ring lease pins the slot while its geometry and pixels are read, from the inject thread's
    // frame capture until the encoder's source read completes, so both readers see one geometry. Nothing
    // clears slotReady: its acquire pairs with mark_ready's release and orders a slot's first geometry
    // and pixels; every later rewrite of the slot is ordered by the lease, not by this flag.
    Geometry ReadGeometry(int slot, size_t mappedBytes) const {
        if (!check_ready(slot))
            return {};
        constexpr size_t headerBytes = (sizeof(ShmemBuffer) + 15) & ~size_t{15};
        if (mappedBytes < headerBytes || slot_size > (mappedBytes - headerBytes) / SLOT_COUNT)
            return {};
        const Geometry value = geometry[slot];
        if (!value.width || !value.height || value.width > max_width || value.height > max_height ||
            value.pitch < static_cast<uint64_t>(value.width) * 4 ||
            static_cast<uint64_t>(value.pitch) * value.height > slot_size)
            return {};
        return value;
    }

    void reset_ready(int slot) {
        if (slot >= 0 && slot < SLOT_COUNT) {
            slotReady[slot].store(false, std::memory_order_relaxed);
        }
    }

    // Data follows immediately after this struct
    uint8_t* GetData(int slot) {
        if (slot < 0 || slot >= SLOT_COUNT)
            return nullptr;
        // Align to 16 bytes for SIMD operations if needed
        size_t headerSize = (sizeof(ShmemBuffer) + 15) & ~15;
        uint8_t* base = reinterpret_cast<uint8_t*>(this) + headerSize;
        return base + (slot * slot_size);
    }

    // Calculate actual size needed for given resolution
    static constexpr size_t CalculateSize(uint32_t width, uint32_t height) {
        size_t headerSize = (sizeof(ShmemBuffer) + 15) & ~15;
        return headerSize + (SLOT_COUNT * width * height * 4);
    }
};

enum SharedSystemMetricsValidity : uint32_t {
    SYSTEM_METRIC_GPU_USAGE_VALID = 1u << 0,
    SYSTEM_METRIC_VRAM_USAGE_VALID = 1u << 1,
    SYSTEM_METRIC_VRAM_TOTAL_VALID = 1u << 2,
    SYSTEM_METRIC_CPU_TEMPERATURE_VALID = 1u << 3,
    SYSTEM_METRIC_GPU_TEMPERATURE_VALID = 1u << 4,
    SYSTEM_METRIC_CPU_PACKAGE_POWER_VALID = 1u << 5,
    SYSTEM_METRIC_GPU_PACKAGE_POWER_VALID = 1u << 6,
    SYSTEM_METRIC_GPU_FAN_VALID = 1u << 7,
    SYSTEM_METRIC_CPU_CORE_CLOCK_VALID = 1u << 8,
    SYSTEM_METRIC_GPU_CORE_CLOCK_VALID = 1u << 9,
    SYSTEM_METRIC_GPU_MEMORY_CLOCK_VALID = 1u << 10,
    SYSTEM_METRIC_GPU_VOLTAGE_VALID = 1u << 11,
    SYSTEM_METRIC_CPU_MAX_CORE_CLOCK_VALID = 1u << 12,
    SYSTEM_METRIC_GPU_HOTSPOT_TEMPERATURE_VALID = 1u << 13,
    SYSTEM_METRIC_GPU_MEMORY_TEMPERATURE_VALID = 1u << 14,
};

enum SharedSystemMetricsAdapterSource : uint32_t {
    SYSTEM_METRICS_ADAPTER_UNAVAILABLE = 0,
    SYSTEM_METRICS_ADAPTER_HOOK_LUID = 1,
    SYSTEM_METRICS_ADAPTER_PROCESS_ENGINE = 2,
    SYSTEM_METRICS_ADAPTER_RETAINED_PROCESS_ENGINE = 3,
    SYSTEM_METRICS_ADAPTER_CAPTURE_DEVICE = 4,
};

// Main Shared Memory Structure

#pragma pack(pop)
