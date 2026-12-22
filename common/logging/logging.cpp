#include "logging.h"
#include <windows.h>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <memory>
#include <mutex>
#include "log_file_writer.h"
#include "log_privacy.h"

// The process log. g_LogMutex only guards who owns the writer; it is never held while a file is written,
// so a thread that logs waits for nothing but other threads handing over their own line.
static std::mutex g_LogMutex;
// Written under g_LogMutex; a crashing thread reads it without. Never destroyed with the module's other
// statics: an ending process has already killed the writer, which may have died holding its own lock.
static ce::log::CurrentWriter g_LogWriter;
static ce::log::OpenWriters g_SinkWriters;  // of every open Sink
static std::string g_LogDirectory;  // guarded by g_LogMutex
static std::atomic<bool> g_LoggingEnabled{false};
static std::atomic<LogLevel> g_LogLevel{LogLevel::Trace};

namespace ce::log {
class Sink : public std::enable_shared_from_this<Sink> {
public:
    explicit Sink(std::unique_ptr<LineOutput> output)
        : own_(std::make_unique<FileWriter>(std::move(output))), writer(*own_), place_(g_SinkWriters.Add(own_)) {}
    ~Sink() {
        if (place_)
            own_ = place_->Replace(nullptr);  // ended here, unless a crashing thread is still in it
    }
    Sink(const Sink&) = delete;
    Sink& operator=(const Sink&) = delete;

private:
    std::unique_ptr<FileWriter> own_;  // while it has no place

public:
    FileWriter& writer;

private:
    CurrentWriter* const place_;
};
}  // namespace ce::log

namespace {
// The sink this thread writes, or nullptr for the process log. A raw pointer: the SinkScope that
// installed it owns a reference for as long as it is bound.
thread_local ce::log::Sink* t_Sink = nullptr;

// Ends the process log outside the lock: its last lines may wait for a slow disk.
void ReplaceProcessLog(std::unique_ptr<ce::log::FileWriter> writer, std::string directory) {
    std::unique_ptr<ce::log::FileWriter> previous;  // destroyed after the lock is released
    std::lock_guard<std::mutex> lock(g_LogMutex);
    g_LoggingEnabled.store(writer != nullptr, std::memory_order_release);
    g_LogDirectory = std::move(directory);
    previous = g_LogWriter.Replace(std::move(writer));
}
}  // namespace

namespace ce::log {
std::shared_ptr<Sink> OpenSink(const std::string& path) {
    std::unique_ptr<LineOutput> output = OpenFileOutput(path);
    return output ? std::make_shared<Sink>(std::move(output)) : nullptr;
}

std::shared_ptr<Sink> CurrentSink() {
    return t_Sink ? t_Sink->shared_from_this() : nullptr;
}

SinkScope::SinkScope(std::shared_ptr<Sink> sink) : sink_(std::move(sink)), previous_(t_Sink) {
    t_Sink = sink_.get();
}

SinkScope::~SinkScope() {
    t_Sink = previous_;
}
}  // namespace ce::log

void Log_Init(const std::string& filename, LogLevel level) {
    ReplaceProcessLog(nullptr, {});  // the previous file is complete and closed before this one opens
    std::unique_ptr<ce::log::LineOutput> output = ce::log::OpenFileOutput(filename);
    g_LogLevel.store(level, std::memory_order_release);
    if (!output) {
        return;
    }
    const size_t separator = filename.find_last_of("\\/");
    ReplaceProcessLog(std::make_unique<ce::log::FileWriter>(std::move(output)),
                      separator != std::string::npos ? filename.substr(0, separator) : std::string());
}

void Log_Shutdown() {
    ReplaceProcessLog(nullptr, {});
}

void Log_FlushBeforeCrashDump() {
    // Bounded: the crash may have hit a writer itself or a thread that holds its lock.
    constexpr uint64_t kLimitMs = 500;
    const uint64_t begin = GetTickCount64();
    g_LogWriter.Flush(static_cast<uint32_t>(kLimitMs));
    const uint64_t taken = GetTickCount64() - begin;
    g_SinkWriters.Flush(taken < kLimitMs ? static_cast<uint32_t>(kLimitMs - taken) : 0);
}

void Log_SetLevel(LogLevel level) {
    g_LogLevel.store(level, std::memory_order_release);
}

std::string Log_GetDirectory() {
    std::lock_guard<std::mutex> lock(g_LogMutex);
    return g_LogDirectory;
}

LogLevel Log_GetLevel() {
    return g_LogLevel.load(std::memory_order_acquire);
}

bool Log_IsEnabled(LogLevel level) {
    return (t_Sink || g_LoggingEnabled.load(std::memory_order_acquire)) &&
           static_cast<int>(level) <= static_cast<int>(g_LogLevel.load(std::memory_order_acquire));
}

void Log(LogLevel level, const char* format, ...) {
    if (!Log_IsEnabled(level))
        return;

    va_list args;
    va_start(args, format);

    // Format into a buffer first so every line passes through log privacy
    // redaction before it reaches the file. Oversized messages fall back to a
    // heap buffer instead of being truncated.
    char stackBuffer[4096];
    std::unique_ptr<char[]> heapBuffer;
    va_list retryArgs;
    va_copy(retryArgs, args);
    int formatted = vsnprintf(stackBuffer, sizeof(stackBuffer), format, args);
    if (formatted < 0) {
        va_end(args);
        va_end(retryArgs);
        return;
    }
    char* message = stackBuffer;
    if (static_cast<size_t>(formatted) >= sizeof(stackBuffer)) {
        heapBuffer.reset(new char[static_cast<size_t>(formatted) + 1]);
        vsnprintf(heapBuffer.get(), static_cast<size_t>(formatted) + 1, format, retryArgs);
        message = heapBuffer.get();
    }
    const size_t messageLen =
        ce::privacy::RedactUserAccountComponents(message, static_cast<size_t>(formatted));
    va_end(args);
    va_end(retryArgs);

    const char* levelStr = "[INFO]";
    if (level == LogLevel::Trace)
        levelStr = "[TRACE]";
    else if (level == LogLevel::Debug)
        levelStr = "[DEBUG]";
    else if (level == LogLevel::Error)
        levelStr = "[ERROR]";
    else if (level == LogLevel::Warn)
        levelStr = "[WARN]";

    const std::string_view line(message, messageLen);
    if (ce::log::Sink* const sink = t_Sink) {
        sink->writer.Append(levelStr, line);
        return;
    }
    std::lock_guard<std::mutex> lock(g_LogMutex);
    if (ce::log::FileWriter* const writer = g_LogWriter.Get()) {
        writer->Append(levelStr, line);
    }
}

void LogInfo(const char* format, ...) {
    if (!Log_IsEnabled(LogLevel::Info))
        return;
    va_list args;
    va_start(args, format);
    // Helper to avoid duplicate va_list logic, but we can't forward va_list
    // easily to Log(...) without vLog So implementing directly or forwarding
    // string
    char buffer[2048];
    vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    Log(LogLevel::Info, "%s", buffer);
}

void LogError(const char* format, ...) {
    if (!Log_IsEnabled(LogLevel::Error))
        return;
    va_list args;
    va_start(args, format);
    char buffer[2048];
    vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    Log(LogLevel::Error, "%s", buffer);
}

void LogDebug(const char* format, ...) {
    if (!Log_IsEnabled(LogLevel::Debug))
        return;
    va_list args;
    va_start(args, format);
    char buffer[2048];
    vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    Log(LogLevel::Debug, "%s", buffer);
}

void LogWarn(const char* format, ...) {
    if (!Log_IsEnabled(LogLevel::Warn))
        return;
    va_list args;
    va_start(args, format);
    char buffer[2048];
    vsnprintf(buffer, sizeof(buffer), format, args);
    va_end(args);
    Log(LogLevel::Warn, "%s", buffer);
}

int64_t Log_GetQpcUs() {
    static const int64_t qpcFreq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();

    LARGE_INTEGER now = {};
    QueryPerformanceCounter(&now);
    return (now.QuadPart * 1000000) / qpcFreq;
}
