#include "pipeline_device_lock.h"

#include <utility>

void PipelineDeviceLock::Bind(ID3D11Multithread* device) {
    if (device)
        device->AddRef();
    ce::ComGuard<ID3D11Multithread> previous(device);
    {
        std::lock_guard<std::mutex> lock(boundMutex_);
        std::swap(bound_, previous);
    }
}

ce::ComGuard<ID3D11Multithread> PipelineDeviceLock::Bound() const {
    std::lock_guard<std::mutex> lock(boundMutex_);
    if (bound_)
        bound_->AddRef();
    return ce::ComGuard<ID3D11Multithread>(bound_.get());
}

void PipelineDeviceLock::lock() {
    const DWORD self = GetCurrentThreadId();
    if (owner_.load(std::memory_order_relaxed) == self) {
        ++depth_;
        return;
    }
    for (;;) {
        ce::ComGuard<ID3D11Multithread> device = Bound();
        if (device)
            device->Enter();
        mutex_.lock();
        // A device bound while this thread waited has to be entered before the mutex like any other.
        if (Bound().get() == device.get()) {
            entered_ = std::move(device);
            depth_ = 1;
            owner_.store(self, std::memory_order_relaxed);
            return;
        }
        mutex_.unlock();
        if (device)
            device->Leave();
    }
}

void PipelineDeviceLock::unlock() {
    if (--depth_ > 0)
        return;
    const ce::ComGuard<ID3D11Multithread> device = std::move(entered_);
    owner_.store(0, std::memory_order_relaxed);
    mutex_.unlock();
    if (device)
        device->Leave();
}
