#include "test_config_shared.h"

#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "common/logging/log_file_writer.h"
#include "common/logging/logging.h"

// A log file that does not answer must not hold up the thread that logs: those threads encode the picture
// and place the sound (2026-12-18: 1.1 s of a recording lost to one write of the log).

namespace {

using ce::log::FileWriter;

// A file whose writes return only while it is open for business.
class StallingFile {
public:
    class Output final : public ce::log::LineOutput {
    public:
        explicit Output(std::shared_ptr<StallingFile> file) : file_(std::move(file)) {}
        void Write(std::string_view lines) override {
            std::unique_lock<std::mutex> lock(file_->mutex_);
            ++file_->entered_;
            file_->changed_.notify_all();
            file_->changed_.wait(lock, [&] { return !file_->stalled_; });
            file_->text_.append(lines);
        }

    private:
        std::shared_ptr<StallingFile> file_;
    };

    void Stall() {
        std::lock_guard<std::mutex> lock(mutex_);
        stalled_ = true;
    }
    void Resume() {
        std::lock_guard<std::mutex> lock(mutex_);
        stalled_ = false;
        changed_.notify_all();
    }
    void WaitUntilWriterIsInside(int writes) {
        std::unique_lock<std::mutex> lock(mutex_);
        changed_.wait(lock, [&] { return entered_ >= writes; });
    }
    std::string Text() {
        std::lock_guard<std::mutex> lock(mutex_);
        return text_;
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    std::string text_;
    int entered_ = 0;
    bool stalled_ = false;
};

size_t Count(const std::string& text, const std::string& needle) {
    size_t count = 0;
    for (size_t at = text.find(needle); at != std::string::npos; at = text.find(needle, at + needle.size()))
        ++count;
    return count;
}

}  // namespace

TEST(LogFileWriterTest, LoggingGoesOnWhileTheFileDoesNotAnswer) {
    auto file = std::make_shared<StallingFile>();
    file->Stall();
    {
        FileWriter writer(std::make_unique<StallingFile::Output>(file));
        writer.Append("[INFO]", "first");
        file->WaitUntilWriterIsInside(1);
        // The writer is inside a write that does not return. If Append waited for it, the test would hang here.
        for (int i = 0; i < 1000; ++i) {
            writer.Append("[INFO]", "line " + std::to_string(i) + ";");
        }
        EXPECT_FALSE(writer.Drain(0));
        EXPECT_EQ(file->Text(), "");
        file->Resume();
    }
    const std::string text = file->Text();
    EXPECT_EQ(Count(text, "\n"), 1001u + Count(text, "[LOGGING]"));
    size_t previous = text.find("first");
    ASSERT_NE(previous, std::string::npos);
    for (int i = 0; i < 1000; ++i) {
        const size_t at = text.find("line " + std::to_string(i) + ";");
        ASSERT_NE(at, std::string::npos) << i;
        ASSERT_GT(at, previous) << i;
        previous = at;
    }
}

TEST(LogFileWriterTest, WhatWasAppendedIsWithTheSystemOnceDrained) {
    auto file = std::make_shared<StallingFile>();
    FileWriter writer(std::make_unique<StallingFile::Output>(file));
    EXPECT_TRUE(writer.Drain(0));  // nothing to wait for
    for (int i = 0; i < 50; ++i) {
        const std::string line = "entry " + std::to_string(i) + ";";
        writer.Append("[WARN]", line);
        ASSERT_TRUE(writer.Drain(60'000));
        EXPECT_NE(file->Text().find("[WARN] " + line + "\n"), std::string::npos);
    }
}

TEST(LogFileWriterTest, AFileThatStaysAwayCostsCountedLinesNotMemory) {
    auto file = std::make_shared<StallingFile>();
    file->Stall();
    const std::string big(64 * 1024, 'x');
    const size_t lines = FileWriter::kMaxPendingBytes / big.size() + 40;
    {
        FileWriter writer(std::make_unique<StallingFile::Output>(file));
        writer.Append("[INFO]", "first");
        file->WaitUntilWriterIsInside(1);
        for (size_t i = 0; i < lines; ++i) {
            writer.Append("[INFO]", big);
        }
        file->Resume();
        EXPECT_TRUE(writer.Drain(60'000));
        file->WaitUntilWriterIsInside(2);
        writer.Append("[INFO]", "after");
    }
    const std::string text = file->Text();
    const size_t kept = Count(text, big + "\n");
    EXPECT_LT(kept, lines);
    EXPECT_LE(kept * big.size(), FileWriter::kMaxPendingBytes + big.size());
    const std::string notice = std::to_string(lines - kept) + " line(s) dropped here";
    const size_t noticeAt = text.find(notice);
    ASSERT_NE(noticeAt, std::string::npos) << notice;
    EXPECT_GT(noticeAt, text.rfind(big));  // the gap is announced where it is
}

TEST(LogFileWriterTest, ThreadsThatLogTogetherKeepTheirOwnOrder) {
    auto file = std::make_shared<StallingFile>();
    {
        FileWriter writer(std::make_unique<StallingFile::Output>(file));
        std::vector<std::thread> threads;
        threads.reserve(4);
        for (int id = 0; id < 4; ++id) {
            threads.emplace_back([&writer, id] {
                for (int i = 0; i < 500; ++i) {
                    writer.Append("[INFO]", "t" + std::to_string(id) + "-" + std::to_string(i) + ";");
                }
            });
        }
        for (std::thread& thread : threads) {
            thread.join();
        }
    }
    const std::string text = file->Text();
    for (int id = 0; id < 4; ++id) {
        size_t previous = 0;
        for (int i = 0; i < 500; ++i) {
            const size_t at = text.find("] t" + std::to_string(id) + "-" + std::to_string(i) + ";\n");
            ASSERT_NE(at, std::string::npos) << id << "/" << i;
            ASSERT_GE(at, previous) << id << "/" << i;
            previous = at;
        }
    }
}

// A program that crashes flushes its log without a lock, and the log may be closed at that very moment.
TEST(LogFileWriterTest, AWriterSomebodyStillFlushesIsNotEndedUnderThem) {
    auto file = std::make_shared<StallingFile>();
    file->Stall();
    ce::log::CurrentWriter current;
    EXPECT_EQ(current.Replace(std::make_unique<FileWriter>(std::make_unique<StallingFile::Output>(file))), nullptr);
    FileWriter* const writer = current.Get();
    writer->Append("[INFO]", "the last line");
    file->WaitUntilWriterIsInside(1);
    bool flushed = false;
    std::thread crashing([&] { flushed = current.Flush(60'000); });
    while (!current.Flushing())
        std::this_thread::yield();

    EXPECT_EQ(current.Replace(nullptr), nullptr) << "handed out while a flush may be in it";
    EXPECT_EQ(current.Get(), nullptr);
    file->Resume();
    crashing.join();
    EXPECT_TRUE(flushed);
    EXPECT_TRUE(writer->Drain(60'000));
    EXPECT_NE(file->Text().find("the last line"), std::string::npos);

    // Nobody flushes any more: the next one is handed back and can be ended.
    EXPECT_EQ(current.Replace(std::make_unique<FileWriter>(std::make_unique<StallingFile::Output>(file))), nullptr);
    EXPECT_NE(current.Replace(nullptr), nullptr);
}

// The roles of a recording write their own files inside the main process, and a crash must not lose the end of any.
TEST(LogFileWriterTest, AFlushOfEveryOpenLogWaitsForAllOfThem) {
    ce::log::OpenWriters open;
    EXPECT_TRUE(open.Flush(0)) << "nothing is open";
    std::vector<std::shared_ptr<StallingFile>> files;
    std::vector<ce::log::CurrentWriter*> places;
    for (int index = 0; index < 3; ++index) {
        files.push_back(std::make_shared<StallingFile>());
        files.back()->Stall();
        auto writer = std::make_unique<FileWriter>(std::make_unique<StallingFile::Output>(files.back()));
        FileWriter* const added = writer.get();
        places.push_back(open.Add(writer));
        ASSERT_NE(places.back(), nullptr);
        EXPECT_EQ(writer, nullptr);
        EXPECT_EQ(places.back()->Get(), added);
        added->Append("[INFO]", "the last line");
        files.back()->WaitUntilWriterIsInside(1);
    }
    EXPECT_FALSE(open.Flush(0));
    files[0]->Resume();
    files[1]->Resume();
    EXPECT_FALSE(open.Flush(20)) << "one of them still does not answer, and that has to end";
    files[2]->Resume();
    EXPECT_TRUE(open.Flush(60'000));
    for (const auto& file : files)
        EXPECT_NE(file->Text().find("the last line"), std::string::npos);
    for (ce::log::CurrentWriter* place : places)
        EXPECT_NE(place->Replace(nullptr), nullptr) << "ended by its owner";
}

TEST(LogFileWriterTest, ALogWithoutAPlaceStaysWithItsOwner) {
    ce::log::OpenWriters open;
    auto file = std::make_shared<StallingFile>();
    const auto another = [&] { return std::make_unique<FileWriter>(std::make_unique<StallingFile::Output>(file)); };
    std::vector<ce::log::CurrentWriter*> places;
    for (size_t index = 0; index < ce::log::OpenWriters::kMost; ++index) {
        auto writer = another();
        places.push_back(open.Add(writer));
        ASSERT_NE(places.back(), nullptr);
    }
    auto oneMore = another();
    EXPECT_EQ(open.Add(oneMore), nullptr);
    ASSERT_NE(oneMore, nullptr);
    EXPECT_NE(places[5]->Replace(nullptr), nullptr);
    EXPECT_EQ(open.Add(oneMore), places[5]) << "a closed log makes room";
    for (ce::log::CurrentWriter* place : places)
        EXPECT_NE(place->Replace(nullptr), nullptr);
}

TEST(LogFileWriterTest, ConcurrentDrainWaitersAllWakeFromOneCompletedBatch) {
    auto file = std::make_shared<StallingFile>();
    file->Stall();
    FileWriter writer(std::make_unique<StallingFile::Output>(file));
    writer.Append("[INFO]", "shared batch");
    file->WaitUntilWriterIsInside(1);
    std::atomic<int> passed{0};
    std::vector<std::thread> waiters;
    waiters.reserve(4);
    for (int i = 0; i < 4; ++i) {
        waiters.emplace_back([&] {
            if (writer.Drain(60'000)) {
                passed.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    file->Resume();
    for (std::thread& waiter : waiters) {
        waiter.join();
    }
    EXPECT_EQ(passed.load(), 4);
    EXPECT_NE(file->Text().find("shared batch"), std::string::npos);
}

TEST(LogFileWriterTest, TheProcessLogIsCompleteAfterShutdownAndReadableAfterAFlush) {
    const std::string path = MakeTestPath("test_log_file_writer.log");
    Log_Init(path, LogLevel::Debug);
    LogInfo("before the flush");
    const std::string rolePath = MakeTestPath("test_log_file_writer_role.log");
    auto role = ce::log::OpenSink(rolePath);
    ASSERT_NE(role, nullptr);
    {
        ce::log::SinkScope scope(role);
        LogInfo("a role before the flush");
    }
    // A crash waits half a second for the writers and no longer, which may be too short on a busy computer.
    for (int flush = 0; flush < 600 && ReadTextFile(rolePath).find("before the flush") == std::string::npos; ++flush)
        Log_FlushBeforeCrashDump();
    Log_FlushBeforeCrashDump();
    EXPECT_NE(ReadTextFile(path).find("[INFO] before the flush"), std::string::npos);
    EXPECT_NE(ReadTextFile(rolePath).find("[INFO] a role before the flush"), std::string::npos);
    role.reset();
    remove(rolePath.c_str());
    for (int i = 0; i < 200; ++i) {
        LogDebug("tail %d;", i);
    }
    Log_Shutdown();
    Log_FlushBeforeCrashDump();  // without a log there is nothing to wait for
    EXPECT_NE(ReadTextFile(path).find("[DEBUG] tail 199;"), std::string::npos);
    Log_SetLevel(LogLevel::Trace);
    remove(path.c_str());
}
