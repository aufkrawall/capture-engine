#pragma once

#include <deque>
#include <functional>
#include <mutex>
#include <thread>

namespace ce::audio {

// Work that would hold up the thread that reads the sound: opening, closing and measuring devices. The tasks run one
// after another, on a thread that exists only while there are any.
class SideTasks {
public:
    using Run = std::function<void(std::function<void()>)>;

    // `threadName`: a literal. `instead`: runs the tasks itself; a simulation does them on the spot.
    explicit SideTasks(const char* threadName, Run instead = nullptr);
    ~SideTasks();
    SideTasks(const SideTasks&) = delete;
    SideTasks& operator=(const SideTasks&) = delete;

    void Add(std::function<void()> task);
    // Returns once every task added before is done. One added meanwhile may still run.
    void Finish();

private:
    const char* const threadName_;
    const Run instead_;
    std::mutex mutex_;
    std::deque<std::function<void()>> tasks_;  // guarded by mutex_
    bool running_ = false;                     // guarded by mutex_
    std::thread thread_;                       // guarded by mutex_
};

}  // namespace ce::audio
