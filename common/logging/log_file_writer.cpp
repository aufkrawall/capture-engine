#include "log_file_writer.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>

#include "common/config/config.h"
#include "common/platform/thread_label.h"

namespace ce::log {
namespace {

// A write that takes this long used to cost the recording frames; a log that shows it explains a hitch
// other programs had at the same moment.
constexpr int64_t kSlowWriteUs = 50'000;
constexpr uint32_t kMaxSlowReports = 16;

int64_t NowUs() {
    static const int64_t frequency = [] {
        LARGE_INTEGER value;
        QueryPerformanceFrequency(&value);
        return value.QuadPart;
    }();
    LARGE_INTEGER now = {};
    QueryPerformanceCounter(&now);
    return now.QuadPart / frequency * 1'000'000 + now.QuadPart % frequency * 1'000'000 / frequency;
}

class FileOutput final : public LineOutput {
public:
    explicit FileOutput(FILE* file) : file_(file) {}
    ~FileOutput() override {
        fclose(file_);
    }
    FileOutput(const FileOutput&) = delete;
    FileOutput& operator=(const FileOutput&) = delete;

    void Write(std::string_view lines) override {
        fwrite(lines.data(), 1, lines.size(), file_);
        fflush(file_);
    }

private:
    FILE* const file_;
};

}  // namespace

std::unique_ptr<LineOutput> OpenFileOutput(const std::string& path) {
    FILE* file = fopen(path.c_str(), "w");  // Overwrite on new run
    if (!file) {
        return nullptr;
    }
    // Every write is a whole batch followed by a flush; the buffer only saves the line end translation
    // from going to the system in pieces.
    setvbuf(file, nullptr, _IOFBF, 64 * 1024);
    fprintf(file, "[BUILD] Version=%s Built=%s\n", GetCaptureVersion(), GetBuildTimestamp());
    fflush(file);
    return std::make_unique<FileOutput>(file);
}

FileWriter::FileWriter(std::unique_ptr<LineOutput> output)
    : output_(std::move(output)), batchWritten_(CreateEventW(nullptr, FALSE, FALSE, nullptr)) {
    try {
        thread_ = std::thread([this] { Run(); });
    } catch (...) {
        if (batchWritten_) {
            CloseHandle(batchWritten_);
            batchWritten_ = nullptr;
        }
        throw;
    }
}

FileWriter::~FileWriter() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
    }
    wake_.notify_one();
    thread_.join();
    if (batchWritten_) {
        CloseHandle(batchWritten_);
    }
}

void FileWriter::Append(const char* level, std::string_view message) {
    bool wakeWriter = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (pending_.size() >= kMaxPendingBytes) {
            ++dropped_;
            return;
        }
        AppendLocked(level, message);
        wakeWriter = writerWaiting_;
        writerWaiting_ = false;
    }
    if (wakeWriter) {
        wake_.notify_one();
    }
}

void FileWriter::AppendLocked(const char* level, std::string_view message) {
    SYSTEMTIME local = {};
    GetLocalTime(&local);
    char prefix[64];
    const int length = snprintf(prefix, sizeof(prefix), "[%04u-%02u-%02u %02u:%02u:%02u.%03u] %s ", local.wYear,
                                local.wMonth, local.wDay, local.wHour, local.wMinute, local.wSecond,
                                local.wMilliseconds, level);
    pending_.append(prefix, static_cast<size_t>(std::clamp<int>(length, 0, sizeof(prefix) - 1)));
    pending_.append(message);
    pending_.push_back('\n');
    appended_.fetch_add(1, std::memory_order_release);
}

void FileWriter::ReportLocked(int64_t writeUs, uint64_t linesBehind) {
    char text[200];
    if (writeUs >= kSlowWriteUs && slowReports_ < kMaxSlowReports) {
        ++slowReports_;
        snprintf(text, sizeof(text),
                 "[LOGGING] Writing this file took %lld ms; %llu line(s) waited in memory, no thread waited%s",
                 static_cast<long long>(writeUs / 1000), static_cast<unsigned long long>(linesBehind),
                 slowReports_ == kMaxSlowReports ? " (further slow writes are not reported)" : "");
        AppendLocked("[WARN]", text);
    }
    if (dropped_ > 0) {
        snprintf(text, sizeof(text), "[LOGGING] %llu line(s) dropped here: this file could not be written for too long",
                 static_cast<unsigned long long>(dropped_));
        dropped_ = 0;
        AppendLocked("[WARN]", text);
    }
}

void FileWriter::Run() {
    ce::platform::NameCurrentThread("CE log writer");
    std::string batch;
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        if (pending_.empty()) {
            if (stopping_) {
                return;
            }
            writerWaiting_ = true;
            wake_.wait(lock, [this] { return !pending_.empty() || stopping_; });
            writerWaiting_ = false;
            continue;
        }
        batch.swap(pending_);
        const uint64_t batchEnd = appended_.load(std::memory_order_relaxed);
        lock.unlock();

        const int64_t startUs = NowUs();
        output_->Write(batch);
        const int64_t writeUs = NowUs() - startUs;
        batch.clear();

        lock.lock();
        const uint64_t linesBehind = appended_.load(std::memory_order_relaxed) - batchEnd;
        written_.store(batchEnd, std::memory_order_release);
        if (batchWritten_) {
            SetEvent(batchWritten_);
        }
        ReportLocked(writeUs, linesBehind);
    }
}

bool FileWriter::Drain(uint32_t limitMs) const {
    const uint64_t target = appended_.load(std::memory_order_acquire);
    const uint64_t deadline = GetTickCount64() + limitMs;
    bool consumed = false;
    const auto passBaton = [&] {
        // Pass the auto-reset event on to any other concurrent Drain() waiter.
        if (consumed && batchWritten_) {
            SetEvent(batchWritten_);
        }
    };
    while (written_.load(std::memory_order_acquire) < target) {
        const uint64_t now = GetTickCount64();
        if (!batchWritten_ || now >= deadline) {
            passBaton();
            return false;
        }
        if (WaitForSingleObject(batchWritten_, static_cast<DWORD>(deadline - now)) == WAIT_OBJECT_0) {
            consumed = true;
        }
    }
    passBaton();
    return true;
}

std::unique_ptr<FileWriter> CurrentWriter::Replace(std::unique_ptr<FileWriter> next) {
    FileWriter* const previous = writer_.exchange(next.release());
    // Flush() announces itself before it takes the pointer, so one that is not announced by now has the new one.
    return std::unique_ptr<FileWriter>(Flushing() ? nullptr : previous);
}

bool CurrentWriter::Flush(uint32_t limitMs) {
    flushes_.fetch_add(1);
    const FileWriter* const writer = writer_.load();
    const bool written = !writer || writer->Drain(limitMs);
    flushes_.fetch_sub(1);
    return written;
}

CurrentWriter* OpenWriters::Add(std::unique_ptr<FileWriter>& writer) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (CurrentWriter& place : places_) {
        if (!place.Get()) {
            place.Replace(std::move(writer));
            return &place;
        }
    }
    return nullptr;
}

bool OpenWriters::Flush(uint32_t limitMs) {
    const uint64_t deadline = GetTickCount64() + limitMs;
    bool written = true;
    for (CurrentWriter& place : places_) {
        const uint64_t now = GetTickCount64();
        written = place.Flush(now < deadline ? static_cast<uint32_t>(deadline - now) : 0) && written;
    }
    return written;
}

}  // namespace ce::log
