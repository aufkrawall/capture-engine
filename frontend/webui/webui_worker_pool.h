// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// Bounded worker pool for blocking Web UI routes (llm-wiki/webui-plan.md section 3 "Threads").
//
// The HTTP server's WSAPoll loop stays responsive for SSE pings, 4 Hz status frames, and fast snapshot routes while
// blocking routes (folder pickers, agent IPC, media segmenting, game discovery, and overlay/camera previews) run on
// dedicated below-normal-priority worker threads. The pool owns its thread lifetime, bounded queue, and clean stop.

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace ce::frontend::webui {

struct WebUiWorkerPoolConfig {
    size_t thread_count = 2;
    size_t max_queue = 32;
    bool below_normal_priority = true;
};

class WebUiWorkerPool {
public:
    WebUiWorkerPool() = default;
    ~WebUiWorkerPool();
    WebUiWorkerPool(const WebUiWorkerPool&) = delete;
    WebUiWorkerPool& operator=(const WebUiWorkerPool&) = delete;

    // Starts `config.thread_count` worker threads. Idempotent while already running; a thread_count of 0 is a no-op.
    void Start(WebUiWorkerPoolConfig config = {});
    // Rejects new submissions, wakes all workers, and joins them once in-flight tasks finish. Idempotent.
    void Stop();

    // Enqueues one task. Returns false when stopped or when the queue has reached max_queue (caller answers 503).
    bool Submit(std::function<void()> task);

    // Number of queued plus currently executing tasks.
    size_t Pending() const;
    bool running() const;

private:
    void WorkerLoop(bool below_normal_priority);

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> queue_;
    std::vector<std::thread> threads_;
    size_t max_queue_ = 32;
    size_t in_flight_ = 0;
    bool running_ = false;
};

}  // namespace ce::frontend::webui
