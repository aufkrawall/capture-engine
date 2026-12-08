// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/webui/webui_worker_pool.h"

#include <windows.h>

#include <utility>

namespace ce::frontend::webui {

WebUiWorkerPool::~WebUiWorkerPool() {
    Stop();
}

void WebUiWorkerPool::Start(WebUiWorkerPoolConfig config) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_ || config.thread_count == 0)
        return;
    max_queue_ = config.max_queue == 0 ? 1 : config.max_queue;
    running_ = true;
    threads_.reserve(config.thread_count);
    for (size_t index = 0; index < config.thread_count; ++index)
        threads_.emplace_back(&WebUiWorkerPool::WorkerLoop, this, config.below_normal_priority);
}

void WebUiWorkerPool::Stop() {
    std::vector<std::thread> to_join;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_ && threads_.empty())
            return;
        running_ = false;
        // Drop queued tasks that never started; tasks already executing finish cleanly before join.
        queue_.clear();
        to_join.swap(threads_);
    }
    cv_.notify_all();
    for (std::thread& worker : to_join) {
        if (worker.joinable())
            worker.join();
    }
}

bool WebUiWorkerPool::Submit(std::function<void()> task) {
    if (!task)
        return false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_ || queue_.size() >= max_queue_)
            return false;
        queue_.push_back(std::move(task));
    }
    cv_.notify_one();
    return true;
}

size_t WebUiWorkerPool::Pending() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_.size() + in_flight_;
}

bool WebUiWorkerPool::running() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return running_;
}

void WebUiWorkerPool::WorkerLoop(bool below_normal_priority) {
    if (below_normal_priority)
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;) {
        std::function<void()> task;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this]() { return !running_ || !queue_.empty(); });
            if (!running_ && queue_.empty())
                return;
            task = std::move(queue_.front());
            queue_.pop_front();
            ++in_flight_;
        }
        try {
            task();
        } catch (...) {
            // A worker must never terminate the process; callers own exception-free response writing.
            OutputDebugStringA("[WebUI.Worker] unhandled exception in worker task\n");
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            --in_flight_;
        }
    }
}

}  // namespace ce::frontend::webui
