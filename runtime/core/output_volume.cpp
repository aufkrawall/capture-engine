// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "runtime/core/output_volume.h"

#include "common/capture/reserved_capture_output.h"
#include "common/logging/log_meter.h"
#include "common/logging/logging.h"
#include "common/platform/path_utils.h"
#include "common/platform/thread_wait.h"

#include <windows.h>

#include <algorithm>
#include <exception>
#include <filesystem>
#include <utility>

namespace ce::engine {
namespace {

constexpr uint64_t kLiveRefreshMs = 5000;
constexpr uint64_t kIdleRefreshMs = 60000;
// How long the destructor waits between two attempts to break a query. Cancelling reaches only a call the worker is in
// at that moment, so it is repeated until the worker has left.
constexpr DWORD kCancelRetryMs = 20;

// The configured output folder as an absolute path, resolved like ResolveCaptureDirectory resolves it but without
// creating anything: a runtime that never records leaves no folder behind. The drive letter of a mapped share becomes
// its UNC path, because an elevated process does not see the user's drive letters.
std::filesystem::path OutputDirectory(const std::string& configuredDirectory) {
    const std::filesystem::path package = ce::capture_output::GetPackageDirectory();
    if (configuredDirectory.empty())
        return package;
    std::filesystem::path directory(
        ce::capture_output::ExpandConfiguredPathReferences(std::filesystem::path(configuredDirectory).wstring()));
    if (directory.is_relative())
        directory = package / directory;
    return ce::path::ResolveMappedDrivePath(directory).path;
}

uint64_t QueryWindows(const std::string& configuredDirectory, const std::atomic<bool>& stop) {
    std::wstring folder = OutputDirectory(configuredDirectory).wstring();
    std::replace(folder.begin(), folder.end(), L'/', L'\\');
    if (folder.empty() || folder.back() != L'\\')
        folder += L'\\';
    DWORD error = ERROR_SUCCESS;
    // The folder itself first, since a volume can be mounted into a folder; media creates it with the first recording,
    // so a missing one is answered by the nearest folder that exists.
    for (; !folder.empty() && !stop.load(std::memory_order_acquire); folder = ParentVolumeFolder(folder)) {
        ULARGE_INTEGER available{};
        if (GetDiskFreeSpaceExW(folder.c_str(), &available, nullptr, nullptr))
            return available.QuadPart;
        error = GetLastError();
    }
    static ce::log_meter::ChangeGate gate;
    if (!stop.load(std::memory_order_acquire)) {
        if (const auto verdict = gate.Observe(ce::log_meter::FieldKey(error)))
            LogWarn("[RuntimeTelemetry] the output volume's free space could not be read: error=%lu (+%llu unchanged)",
                    error, static_cast<unsigned long long>(verdict.suppressed));
    }
    return 0;
}

size_t CountNames(const std::wstring& folder) {
    size_t names = 0;
    for (size_t at = 0; at < folder.size(); ++at)
        names += folder[at] != L'\\' && (at == 0 || folder[at - 1] == L'\\') ? 1 : 0;
    return names;
}

}  // namespace

std::wstring ParentVolumeFolder(const std::wstring& folder) {
    if (folder.size() < 2)
        return {};
    const size_t end = folder.find_last_of(L'\\', folder.size() - 2);
    if (end == std::wstring::npos)
        return {};
    std::wstring parent = folder.substr(0, end + 1);
    // The names that make up the root: \\?\UNC\server\share\, \\server\share\ or \\?\C:\, and C:\.
    const size_t root = parent.rfind(L"\\\\?\\UNC\\", 0) == 0 ? 4 : parent.rfind(L"\\\\", 0) == 0 ? 2 : 1;
    return CountNames(parent) < root ? std::wstring() : parent;
}

OutputVolume::OutputVolume() : OutputVolume(&QueryWindows) {}

OutputVolume::OutputVolume(Query query) : query_(std::move(query)) {}

OutputVolume::~OutputVolume() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_.store(true, std::memory_order_release);
    }
    wake_.notify_all();
    if (!worker_.joinable())
        return;
    const HANDLE thread = ce::Win32ThreadHandle(worker_);
    while (thread && WaitForSingleObject(thread, kCancelRetryMs) == WAIT_TIMEOUT)
        CancelSynchronousIo(thread);
    worker_.join();
}

uint64_t OutputVolume::FreeBytes(const std::string& configuredDirectory, bool live, uint64_t nowMs) {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool moved = !asked_ || configuredDirectory != directory_;
    if (moved)
        freeBytes_ = 0;  // another folder's answer says nothing about this one
    // A recording that starts or ends makes the answer due at once: the next one is what the page shows with it.
    const bool due = moved || live != live_ || nowMs - askedMs_ >= (live ? kLiveRefreshMs : kIdleRefreshMs);
    live_ = live;
    if (!due || (pending_ && !moved))
        return freeBytes_;
    asked_ = true;
    directory_ = configuredDirectory;
    askedMs_ = nowMs;
    pending_ = true;
    if (!worker_.joinable()) {
        try {
            worker_ = std::thread(&OutputVolume::Run, this);
        } catch (const std::exception& error) {
            pending_ = false;  // asked again when the next answer is due
            LogWarn("[RuntimeTelemetry] the output volume worker could not start: %s", error.what());
        }
    }
    wake_.notify_all();
    return freeBytes_;
}

void OutputVolume::Run() {
    // A drive without a medium must answer an error, not raise a dialog.
    SetThreadErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX, nullptr);
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        wake_.wait(lock, [this] { return pending_ || stop_.load(std::memory_order_acquire); });
        if (stop_.load(std::memory_order_acquire))
            return;
        const std::string directory = directory_;
        lock.unlock();
        uint64_t freeBytes = 0;
        try {
            freeBytes = query_(directory, stop_);
        } catch (const std::exception&) {
            freeBytes = 0;  // a folder name no path can be made of has no volume
        }
        lock.lock();
        // The setting may have moved while the query ran; then pending_ still stands for the new folder.
        if (directory == directory_) {
            freeBytes_ = freeBytes;
            pending_ = false;
        }
    }
}

}  // namespace ce::engine
