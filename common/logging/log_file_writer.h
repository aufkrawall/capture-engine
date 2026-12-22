#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

namespace ce::log {

// Where the lines of one log go. The product writes a file; tests put a file that does not answer here.
class LineOutput {
public:
    virtual ~LineOutput() = default;
    // Hands over complete lines and returns once the system has them, so they survive this process.
    virtual void Write(std::string_view lines) = 0;
};

// Opens (truncates) `path` as a text file and writes the [BUILD] header line. nullptr when it cannot be opened.
std::unique_ptr<LineOutput> OpenFileOutput(const std::string& path);

// One log file, written by a thread of its own.
//
// The threads that log are the threads that record: a write that Windows holds up for a second (a busy
// disk, a virus scanner, a file system journal) would stop the encoder for that second, and did (1.1 s,
// 2026-12-18). Append() therefore only puts the line in memory and never waits for the file. The writer
// takes everything that has gathered and hands it to the system at once, normally within a millisecond,
// so a log is still complete when the process crashes or is ended from outside shortly after.
//
// Lines keep the order in which Append() was entered; time stamps are taken in that order too. When the file
// does not answer for so long that kMaxPendingBytes have gathered, further lines are dropped and counted,
// and the log says so where they are missing. The writer also reports slow writes.
class FileWriter {
public:
    static constexpr size_t kMaxPendingBytes = 16u * 1024u * 1024u;

    explicit FileWriter(std::unique_ptr<LineOutput> output);
    // Writes what is pending, however long the file takes, and ends the thread. Not under the loader lock.
    ~FileWriter();
    FileWriter(const FileWriter&) = delete;
    FileWriter& operator=(const FileWriter&) = delete;

    // `level` is the bracketed word, e.g. "[INFO]". Any thread.
    void Append(const char* level, std::string_view message);

    // Waits until every line appended so far has been handed to the system; false after `limitMs`.
    // Takes no lock and allocates nothing, so a crashing thread may call it.
    bool Drain(uint32_t limitMs) const;

private:
    void Run();
    void AppendLocked(const char* level, std::string_view message);
    void ReportLocked(int64_t writeUs, uint64_t linesBehind);

    const std::unique_ptr<LineOutput> output_;
    std::mutex mutex_;
    std::condition_variable wake_;
    std::string pending_;         // guarded by mutex_
    bool writerWaiting_ = false;  // guarded by mutex_
    bool stopping_ = false;       // guarded by mutex_
    uint64_t dropped_ = 0;        // guarded by mutex_; lines lost since the last report
    uint32_t slowReports_ = 0;    // guarded by mutex_
    std::atomic<uint64_t> appended_{0};
    std::atomic<uint64_t> written_{0};
    void* batchWritten_ = nullptr;  // event, set after every batch
    std::thread thread_;
};

// The writer of the process log: replaced under its owner's lock, flushed by a crashing thread without any.
class CurrentWriter {
public:
    // The lock that guards Replace() guards this too.
    FileWriter* Get() const {
        return writer_.load();
    }
    // Hands the previous writer back to be ended, which writes its last lines. nullptr when there was none, or when a
    // Flush() is still in it: a crash is no time to wait for the thread that crashed, so it then lives on until the
    // process ends.
    std::unique_ptr<FileWriter> Replace(std::unique_ptr<FileWriter> next);
    // FileWriter::Drain for a thread that may have crashed while it held the owner's lock.
    bool Flush(uint32_t limitMs);
    bool Flushing() const {
        return flushes_.load() != 0;
    }

private:
    std::atomic<FileWriter*> writer_{nullptr};
    std::atomic<uint32_t> flushes_{0};
};

// The writers of the other logs a process has open, so that a crashing thread can flush all of them.
class OpenWriters {
public:
    static constexpr size_t kMost = 32;

    // Takes the writer and returns its place; its owner ends it with Replace(nullptr) there. nullptr when there is no
    // place left: `writer` then stays with the caller, and a crash does not wait for its last lines.
    CurrentWriter* Add(std::unique_ptr<FileWriter>& writer);
    // CurrentWriter::Flush for all of them, `limitMs` in all. They write at the same time, each to its own file.
    bool Flush(uint32_t limitMs);

private:
    std::mutex mutex_;  // two that look for a place
    CurrentWriter places_[kMost];
};

}  // namespace ce::log
