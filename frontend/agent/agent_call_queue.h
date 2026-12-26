// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The order in which the web UI's threads reach the agent, which answers one request at a time.
//
// A mutex alone lets the thread that has just released it take it again before a waiting one wakes up, and a page
// collecting a slow picture does exactly that: it asks again as soon as it has its answer. A person who presses Browse
// meanwhile would wait for the picture. Here every call takes its turn in the order it came.

#include <condition_variable>
#include <cstdint>
#include <mutex>

namespace ce::frontend::agent {

class AgentCallQueue {
public:
    // One caller's turn, from the moment every earlier one has ended until this object is gone.
    class Turn {
    public:
        explicit Turn(AgentCallQueue& queue) : queue_(queue) {
            std::unique_lock<std::mutex> lock(queue_.mutex_);
            const uint64_t ticket = queue_.next_++;
            queue_.changed_.wait(lock, [this, ticket] { return queue_.serving_ == ticket; });
        }
        ~Turn() {
            {
                std::lock_guard<std::mutex> lock(queue_.mutex_);
                ++queue_.serving_;
            }
            queue_.changed_.notify_all();
        }
        Turn(const Turn&) = delete;
        Turn& operator=(const Turn&) = delete;

    private:
        AgentCallQueue& queue_;
    };

    AgentCallQueue() = default;
    AgentCallQueue(const AgentCallQueue&) = delete;
    AgentCallQueue& operator=(const AgentCallQueue&) = delete;

    // The callers with a turn or waiting for one.
    uint64_t size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return next_ - serving_;
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    uint64_t next_ = 0;
    uint64_t serving_ = 0;
};

}  // namespace ce::frontend::agent
