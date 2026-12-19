#include "background_close.h"

#include <windows.h>
#include <combaseapi.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <utility>

#include "common/logging/logging.h"
#include "common/platform/thread_label.h"

namespace ce::wgc {

struct BackgroundClose::Shared {
    struct Entry {
        uint64_t id = 0;
        std::string what;
        ULONGLONG startedMs = 0;
        bool stuck = false;
    };

    static constexpr ULONGLONG kOverdueMs = 5000;

    mutable std::mutex mutex;
    std::condition_variable changed;
    std::vector<Entry> running;
    uint64_t lastId = 0;

    uint64_t Add(const char* what) {
        std::lock_guard<std::mutex> lock(mutex);
        running.push_back(Entry{lastId + 1, what ? what : "capture", GetTickCount64(), false});
        return ++lastId;
    }

    void Remove(uint64_t id) {
        Entry finished;
        {
            std::lock_guard<std::mutex> lock(mutex);
            const auto entry =
                std::find_if(running.begin(), running.end(), [id](const Entry& one) { return one.id == id; });
            if (entry == running.end())
                return;
            finished = std::move(*entry);
            running.erase(entry);
        }
        changed.notify_all();
        if (finished.stuck)
            LogInfo("[WGC] Closing the %s finished after all (%llu ms)", finished.what.c_str(),
                    static_cast<unsigned long long>(GetTickCount64() - finished.startedMs));
    }

    // The closes that run for longer than Windows ever needs, for whoever has no end to report them at (screenshots).
    void LogOverdue() const {
        size_t overdue = 0;
        ULONGLONG oldestMs = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            const ULONGLONG now = GetTickCount64();
            for (const Entry& entry : running) {
                const ULONGLONG ageMs = now - entry.startedMs;
                if (ageMs < kOverdueMs)
                    continue;
                ++overdue;
                oldestMs = std::max(oldestMs, ageMs);
            }
        }
        if (overdue != 0)
            LogWarn("[WGC] Windows still has not closed %zu earlier capture object(s), the oldest for %llu ms", overdue,
                    static_cast<unsigned long long>(oldestMs));
    }
};

namespace {

struct CloseStart {
    std::shared_ptr<BackgroundClose::Shared> shared;
    BackgroundClose::Work work;
    std::shared_ptr<ce::log::Sink> sink;
    uint64_t id = 0;
    HMODULE module = nullptr;
    CO_MTA_USAGE_COOKIE apartment = nullptr;
};

void RunWork(BackgroundClose::Work& work) noexcept {
    try {
        if (work)
            work();
    } catch (...) {
        LogWarn("[WGC] Closing a capture object failed with an exception");
    }
    work = nullptr;
}

// Like the engine thread, this one holds a reference on its own module until its last instruction, so a client that
// unloads cengine.dll while Windows still has not answered cannot unmap the code under it.
DWORD WINAPI CloseThreadMain(void* parameter) {
    ce::platform::NameCurrentThread("CE capture close");
    HMODULE module = nullptr;
    {
        const std::unique_ptr<CloseStart> start(static_cast<CloseStart*>(parameter));
        module = start->module;
        const ce::log::SinkScope sink(start->sink);
        RunWork(start->work);
        CoDecrementMTAUsage(start->apartment);
        start->shared->Remove(start->id);
    }
    FreeLibraryAndExitThread(module, 0);
}

// Takes `work` only when it succeeds.
bool StartCloseThread(const std::shared_ptr<BackgroundClose::Shared>& shared, uint64_t id,
                      BackgroundClose::Work& work) {
    auto start = std::make_unique<CloseStart>();
    start->shared = shared;
    start->sink = ce::log::CurrentSink();
    start->id = id;
    // The multithreaded apartment has to outlive the caller, which may leave it right after this: the objects' proxies
    // into the other process belong to it. A thread that joins no apartment itself runs in it while it exists.
    const HRESULT apartment = CoIncrementMTAUsage(&start->apartment);
    if (FAILED(apartment)) {
        LogWarn("[WGC] No multithreaded apartment for closing a capture (hr=0x%08lX)",
                static_cast<unsigned long>(apartment));
        return false;
    }
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&CloseThreadMain),
                            &start->module)) {
        LogWarn("[WGC] Closing a capture cannot pin its module (error=%lu)", GetLastError());
        CoDecrementMTAUsage(start->apartment);
        return false;
    }
    start->work = std::move(work);
    CloseStart* handoff = start.release();  // the thread owns the record from here
    HANDLE thread = CreateThread(nullptr, 0, &CloseThreadMain, handoff, 0, nullptr);
    if (!thread) {
        const DWORD error = GetLastError();
        start.reset(handoff);  // it never started: take the record back
        work = std::move(start->work);
        FreeLibrary(start->module);
        CoDecrementMTAUsage(start->apartment);
        LogWarn("[WGC] The thread for closing a capture failed to start (error=%lu)", error);
        return false;
    }
    CloseHandle(thread);
    return true;
}

}  // namespace

BackgroundClose::BackgroundClose() : shared_(std::make_shared<Shared>()) {}

BackgroundClose::~BackgroundClose() = default;

void BackgroundClose::Begin(const char* what, Work work) noexcept {
    uint64_t id = 0;
    try {
        shared_->LogOverdue();
        id = shared_->Add(what);
        if (StartCloseThread(shared_, id, work))
            return;
    } catch (...) {
        LogWarn("[WGC] Out of memory for closing a capture in the background");
    }
    RunWork(work);
    if (id != 0)
        shared_->Remove(id);
}

std::vector<BackgroundClose::Unfinished> BackgroundClose::Finish(unsigned long timeoutMs) {
    std::vector<Unfinished> unfinished;
    std::unique_lock<std::mutex> lock(shared_->mutex);
    const uint64_t last = shared_->lastId;
    const auto awaited = [last](const Shared::Entry& entry) { return !entry.stuck && entry.id <= last; };
    shared_->changed.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&] {
        return std::none_of(shared_->running.begin(), shared_->running.end(), awaited);
    });
    const ULONGLONG now = GetTickCount64();
    for (Shared::Entry& entry : shared_->running) {
        if (!awaited(entry))
            continue;
        unfinished.push_back(Unfinished{entry.what, now - entry.startedMs});
        entry.stuck = true;
    }
    return unfinished;
}

bool BackgroundClose::HasStuck() const {
    std::lock_guard<std::mutex> lock(shared_->mutex);
    return std::any_of(shared_->running.begin(), shared_->running.end(),
                       [](const Shared::Entry& entry) { return entry.stuck; });
}

BackgroundClose& SystemCaptureClose() {
    static BackgroundClose closes;
    return closes;
}

bool FinishCaptureCloses(BackgroundClose& closes, unsigned long timeoutMs, const std::function<bool()>& writeDump) {
    const std::vector<BackgroundClose::Unfinished> unfinished = closes.Finish(timeoutMs);
    if (unfinished.empty())
        return true;
    for (const BackgroundClose::Unfinished& one : unfinished)
        LogError("[WGC] Windows has not closed the %s for %llu ms; leaving it behind, the recording is not affected",
                 one.what.c_str(), static_cast<unsigned long long>(one.elapsedMs));
    if (writeDump)
        LogInfo("[WGC] Dump of the stuck close: %s", writeDump() ? "written to this session's folder" : "not written");
    return false;
}

}  // namespace ce::wgc
