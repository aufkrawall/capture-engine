#pragma once

// The lock around every D3D11 command sequence of one pipeline. The encoder thread and, on the shared device, the
// screen-capture callback each hold it while their commands must not be split by the other's.
//
// It includes the shared device's own lock (ID3D11Multithread), taken first. Windows 10 raises Windows Graphics
// Capture's FrameArrived on a thread that already owns the device's lock. While this was a mutex beside it, the
// callback came with the device's lock and wanted the mutex, the encoder held the mutex and needed the device's lock
// for its next call: both stood still for good, in the middle of a recording (user report 2026-12-19, build 19045).
// With one order there is no such pair. The same holds for any lock the capture callback takes: whoever holds one of
// those must not call Direct3D on the shared device.

#include <d3d11_4.h>
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <mutex>

#include "common/platform/raii_helpers.h"

// Recursive; usable with std::unique_lock and std::lock_guard.
class PipelineDeviceLock {
public:
    PipelineDeviceLock() = default;
    PipelineDeviceLock(const PipelineDeviceLock&) = delete;
    PipelineDeviceLock& operator=(const PipelineDeviceLock&) = delete;

    // The device whose own lock belongs to this one from now on; null before it exists and before it is released.
    // Multithread protection must be on, or Windows ignores the device's lock.
    void Bind(ID3D11Multithread* device);

    void lock();
    void unlock();

private:
    ce::ComGuard<ID3D11Multithread> Bound() const;

    mutable std::mutex boundMutex_;  // leaf: held only to copy or replace the pointer
    ce::ComGuard<ID3D11Multithread> bound_;

    std::mutex mutex_;  // without a device, and while one is bound or unbound
    std::atomic<DWORD> owner_{0};

    // Owned by the holder.
    uint32_t depth_ = 0;
    ce::ComGuard<ID3D11Multithread> entered_;
};
