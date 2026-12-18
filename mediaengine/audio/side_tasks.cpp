#include "side_tasks.h"

#include <exception>
#include <utility>

#include "common/platform/thread_label.h"
#include "mediaengine/engine/mediaengine.h"  // DLL_Log
#include "mediaengine/engine/mediaengine_handles.h"

namespace ce::audio {

SideTasks::SideTasks(const char* threadName, Run instead) : threadName_(threadName), instead_(std::move(instead)) {}

SideTasks::~SideTasks() {
    try {
        Finish();
    } catch (const std::exception& error) {
        DLL_Log("[%s] A task failed at the end: %s", threadName_, error.what());
    }
}

void SideTasks::Add(std::function<void()> task) {
    if (instead_) {
        instead_(std::move(task));
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    tasks_.push_back(std::move(task));
    if (running_) {
        return;
    }
    if (thread_.joinable()) {
        thread_.join();  // it has run out of tasks and needs the mutex no more
    }
    try {
        thread_ = std::thread(WithInheritedLogRoute([this] {
            ce::platform::NameCurrentThread(threadName_);
            for (;;) {
                std::function<void()> next;
                {
                    std::lock_guard<std::mutex> tasksLock(mutex_);
                    if (tasks_.empty()) {
                        running_ = false;
                        return;
                    }
                    next = std::move(tasks_.front());
                    tasks_.pop_front();
                }
                next();
            }
        }));
        running_ = true;
    } catch (const std::exception& error) {
        DLL_Log("[%s] No thread: %s; tried again with the next task", threadName_, error.what());
    }
}

void SideTasks::Finish() {
    std::thread thread;
    std::deque<std::function<void()>> left;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        thread = std::move(thread_);
        if (!running_) {
            left.swap(tasks_);  // a thread could not be created for them
        }
    }
    if (thread.joinable()) {
        thread.join();
    }
    for (auto& task : left) {
        task();
    }
}

}  // namespace ce::audio
