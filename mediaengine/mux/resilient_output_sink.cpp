// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "resilient_output_sink.h"

#include "common/capture/reserved_capture_output.h"
#include "common/platform/thread_label.h"
#include "mediaengine/engine/mediaengine.h"
#include "mediaengine/engine/mediaengine_handles.h"
#include "output_file_io.h"

extern "C" {
#include <libavformat/avio.h>
#include <libavutil/error.h>
#include <libavutil/mem.h>
}

#include <algorithm>
#include <cerrno>
#include <utility>

namespace ce::mux {
namespace {

using file_io::PathForLog;

constexpr int kAvioBufferSize = 64 * 1024;
// One write to the destination at most. Neighbouring writes are joined up to it.
constexpr size_t kTargetWriteBytes = 1024 * 1024;
constexpr uint64_t kSpoolLimitRefreshBytes = 64ull * 1024ull * 1024ull;
// Bounds how late a waiting thread notices a deadline or the clock; every other change notifies.
constexpr std::chrono::milliseconds kWaitSlice{50};
constexpr double kMiB = 1024.0 * 1024.0;
// The staging file is a capture reservation, which admits only writers that share delete access.
constexpr DWORD kTargetShareMode = ce::capture_output::ReservedCaptureOutput::kWriterShareMode;

HANDLE OpenTarget(const std::filesystem::path& path) {
    return CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, kTargetShareMode, nullptr, OPEN_EXISTING,
                       FILE_ATTRIBUTE_NORMAL, nullptr);
}

bool VolumeSerialOf(HANDLE handle, DWORD* serial) {
    BY_HANDLE_FILE_INFORMATION info{};
    if (handle == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(handle, &info))
        return false;
    *serial = info.dwVolumeSerialNumber;
    return true;
}

// The nearest folder that exists: the spool folder is only made when it is needed.
std::filesystem::path ExistingFolder(std::filesystem::path path) {
    std::error_code ec;
    while (!path.empty() && !std::filesystem::is_directory(path, ec)) {
        const std::filesystem::path parent = path.parent_path();
        if (parent == path)
            return {};
        path = parent;
    }
    return path;
}

bool SameVolume(HANDLE target, const std::filesystem::path& spoolDirectory) {
    HANDLE folder = CreateFileW(ExistingFolder(spoolDirectory).c_str(), 0,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    DWORD targetSerial = 0;
    DWORD spoolSerial = 0;
    const bool known = VolumeSerialOf(target, &targetSerial) && VolumeSerialOf(folder, &spoolSerial);
    if (folder != INVALID_HANDLE_VALUE)
        CloseHandle(folder);
    return known && targetSerial == spoolSerial;
}

}  // namespace

ResilientOutputSink::~ResilientOutputSink() {
    Reset(nullptr, false);
}

int ResilientOutputSink::Open(const std::filesystem::path& stagingPath, AVIOContext** pbOut, Options options) {
    Reset(pbOut, false);
    if (stagingPath.empty() || !pbOut)
        return AVERROR(EINVAL);

    stagingPath_ = stagingPath;
    options_ = std::move(options);
    if (options_.spoolDirectory.empty())
        options_.spoolDirectory = SpoolDirectoryForThisUser();
    RemoveSpoolForStaging(stagingPath_, options_.spoolDirectory);
    spoolPath_ = SpoolPathForStaging(stagingPath_, ChooseSpoolFolder(options_.chosenSpoolFolder, options_.spoolDirectory));

    auto* buffer = static_cast<unsigned char*>(av_malloc(kAvioBufferSize));
    if (!buffer)
        return AVERROR(ENOMEM);
    avioCtx_ = avio_alloc_context(buffer, kAvioBufferSize, 1, this, nullptr, &ResilientOutputSink::AvioWritePacket,
                                  &ResilientOutputSink::AvioSeek);
    if (!avioCtx_) {
        av_free(buffer);
        return AVERROR(ENOMEM);
    }
    avioCtx_->seekable = AVIO_SEEKABLE_NORMAL;

    {
        Lock lock(mutex_);
        ResetStateLocked();
        targetHandle_ = OpenTarget(stagingPath_);
        if (targetHandle_ == INVALID_HANDLE_VALUE) {
            LoseTargetLocked("open_target", GetLastError());
            if (error_ != 0) {
                lock.unlock();
                FreeAvioContext(nullptr);
                return AVERROR(EIO);
            }
        }
        const bool sameDisk = !options_.spoolOnTargetVolume && SameVolume(targetHandle_, spoolPath_.parent_path());
        spoolForSlowTarget_ = options_.spoolForSlowTarget && !spoolPath_.empty() && !sameDisk;
        if (!options_.spoolForSlowTarget || !options_.chosenSpoolFolder.empty())
            DLL_Log("[OutputSpool] local cache for a slow drive: %s, folder '%s'%s", spoolForSlowTarget_ ? "on" : "off",
                    PathForLog(spoolPath_.parent_path()).c_str(), sameDisk ? " (on the recording's own disk)" : "");
        open_ = true;
        threadDone_ = false;
    }
    targetThread_ = std::thread(WithInheritedLogRoute([this] {
        ce::platform::NameCurrentThread("CE media output");
        TargetLoop();
    }));
    *pbOut = avioCtx_;
    return 0;
}

void ResilientOutputSink::ResetStateLocked() {
    pending_.clear();
    frontInFlight_ = false;
    pendingBytes_ = 0;
    spoolCursor_ = 0;
    spoolPayloadBytes_ = 0;
    spoolLimitBytes_ = 0;
    spoolLimitCheckedAt_ = 0;
    spoolStartedMs_ = 0;
    peakBacklogBytes_ = 0;
    position_ = 0;
    logicalSize_ = 0;
    targetSize_ = 0;
    targetBytesWritten_ = 0;
    targetSteps_ = 0;
    drainProgressSteps_ = 0;
    lastReconnectMs_ = 0;
    error_ = 0;
    spooling_ = false;
    usedSpool_ = false;
    offline_ = false;
    reconnectAtClose_ = false;
    finalizePhase_ = false;
    closing_ = false;
    complete_ = false;
    abandon_ = false;
    working_ = false;
    spoolExhausted_ = false;
    pendingSpool_ = false;
    slowWrites_ = {};
}

void ResilientOutputSink::EnterFinalizePhase() noexcept {
    Lock lock(mutex_);
    finalizePhase_ = true;
}

// --- The muxer's side -------------------------------------------------------------------------------------------------

int ResilientOutputSink::AvioWritePacket(void* opaque, const uint8_t* buf, int bufSize) {
    return static_cast<ResilientOutputSink*>(opaque)->WritePacket(buf, bufSize);
}

int64_t ResilientOutputSink::AvioSeek(void* opaque, int64_t offset, int whence) {
    return static_cast<ResilientOutputSink*>(opaque)->Seek(offset, whence);
}

int ResilientOutputSink::WritePacket(const uint8_t* buf, int bufSize) {
    if (bufSize <= 0)
        return 0;
    if (!buf)
        return AVERROR(EINVAL);
    if (options_.isAbortRequested && options_.isAbortRequested())
        return AVERROR_EXIT;
    GiveUpExpiredTargetIo();

    const auto size = static_cast<uint64_t>(bufSize);
    Lock lock(mutex_);
    while (error_ == 0 && !spooling_ && pendingBytes_ + size > options_.memoryBacklogBytes && !pending_.empty()) {
        if (spoolForSlowTarget_) {
            const uint64_t limit = SpoolLimitLocked();
            if (limit > pendingBytes_ + size && StartSpoolLocked(SpoolReason::kSlowTarget, "backlog", ERROR_SUCCESS))
                break;
            DLL_Log("[OutputSpool] WARN: '%s' is slower than the recording and the local disk cannot hold what waits for it "
                    "(limit %.1f MB); the muxer waits instead",
                    PathForLog(stagingPath_).c_str(), static_cast<double>(limit) / kMiB);
            spoolForSlowTarget_ = false;
        }
        if (!WaitForTargetLocked(lock))
            return AVERROR_EXIT;
    }
    // A lost destination ends the recording at the limit; one that is merely slow lets the muxer wait for room.
    while (error_ == 0 && spooling_ && !offline_ && !finalizePhase_ && SpoolBacklogLocked() + size > SpoolLimitLocked()) {
        if (!WaitForTargetLocked(lock))
            return AVERROR_EXIT;
    }
    if (error_ != 0)
        return error_;

    const uint64_t end = position_ + size;
    bool lostWithFullDisk = offline_;
    while (spooling_) {
        if (offline_ && SpoolBacklogLocked() + size > SpoolLimitLocked() + options_.finalizeReserveBytes) {
            spoolExhausted_ = true;
            return AVERROR(ENOSPC);
        }
        if (spool_.Append(position_, buf, static_cast<size_t>(size), std::max(logicalSize_, end)))
            break;
        DLL_Log("[OutputSpool] ERROR: cannot write the local spool '%s' (error=%lu)%s", PathForLog(spoolPath_).c_str(),
                GetLastError(), offline_ ? "" : "; the muxer waits until the destination has caught up");
        // Another program may have filled the disk. A destination that is only slow still takes everything, in time.
        spoolForSlowTarget_ = false;
        while (spooling_ && !offline_ && error_ == 0) {
            if (!WaitForTargetLocked(lock))
                return AVERROR_EXIT;
        }
        if (error_ != 0 || (spooling_ && lostWithFullDisk))
            return error_ != 0 ? error_ : AVERROR(EIO);
        lostWithFullDisk = offline_;
    }
    if (spooling_) {
        spoolPayloadBytes_ += size;
        if (offline_ && !spoolExhausted_ && SpoolBacklogLocked() >= SpoolLimitLocked()) {
            spoolExhausted_ = true;
            DLL_Log("[OutputSpool] WARN: '%s' is unreachable and its local spool reached its limit (%.0f MB); requesting "
                    "an orderly stop so the trailer still fits",
                    PathForLog(stagingPath_).c_str(), static_cast<double>(SpoolBacklogLocked()) / kMiB);
        }
    } else {
        PendingWrite* last = pending_.empty() || (frontInFlight_ && pending_.size() == 1) ? nullptr : &pending_.back();
        if (last && last->offset + last->bytes.size() == position_ && last->bytes.size() + size <= kTargetWriteBytes)
            last->bytes.insert(last->bytes.end(), buf, buf + bufSize);
        else
            pending_.push_back({position_, std::vector<uint8_t>(buf, buf + bufSize)});
        pendingBytes_ += size;
    }
    position_ = end;
    logicalSize_ = std::max(logicalSize_, end);
    peakBacklogBytes_ = std::max(peakBacklogBytes_, spooling_ ? SpoolBacklogLocked() : pendingBytes_);
    lock.unlock();
    changed_.notify_all();
    return bufSize;
}

int64_t ResilientOutputSink::Seek(int64_t offset, int whence) {
    Lock lock(mutex_);
    int64_t base = 0;
    switch (whence & ~AVSEEK_FORCE) {
        case AVSEEK_SIZE:
            return static_cast<int64_t>(logicalSize_);
        case SEEK_SET:
            break;
        case SEEK_CUR:
            base = static_cast<int64_t>(position_);
            break;
        case SEEK_END:
            base = static_cast<int64_t>(logicalSize_);
            break;
        default:
            return AVERROR(EINVAL);
    }
    if (base + offset < 0)
        return AVERROR(EINVAL);
    position_ = static_cast<uint64_t>(base + offset);
    return base + offset;
}

// The muxer waits for the destination. Its own deadline moves on: the destination has one, after which it counts as
// lost, and then this wait ends too. False when the output is being aborted.
bool ResilientOutputSink::WaitForTargetLocked(Lock& lock) {
    changed_.wait_for(lock, kWaitSlice);
    lock.unlock();
    if (options_.onRefreshDeadline)
        options_.onRefreshDeadline();
    GiveUpExpiredTargetIo();
    const bool abort = options_.isAbortRequested && options_.isAbortRequested();
    lock.lock();
    if (targetSteps_ != drainProgressSteps_ && options_.onDrainProgress) {
        drainProgressSteps_ = targetSteps_;
        options_.onDrainProgress();
    }
    return !abort;
}

// --- The spool --------------------------------------------------------------------------------------------------------

uint64_t ResilientOutputSink::NowMs() const {
    return options_.nowMs ? options_.nowMs() : GetTickCount64();
}

uint64_t ResilientOutputSink::SpoolBacklogLocked() const {
    return spool_.IsOpen() ? spool_.End() - spoolCursor_ : 0;
}

// How much may wait in the spool, counted from the front the destination has not taken.
uint64_t ResilientOutputSink::SpoolLimitLocked() {
    if (options_.maxLiveSpoolBytes != 0)
        return options_.maxLiveSpoolBytes;
    const uint64_t backlog = SpoolBacklogLocked();
    const uint64_t taken = targetBytesWritten_ + spoolPayloadBytes_;
    if (spoolLimitBytes_ == 0 || taken - spoolLimitCheckedAt_ >= kSpoolLimitRefreshBytes) {
        ULARGE_INTEGER available{};
        const std::filesystem::path folder = ExistingFolder(spoolPath_.parent_path());
        const bool known = !folder.empty() && GetDiskFreeSpaceExW(folder.c_str(), &available, nullptr, nullptr);
        const uint64_t spare = known && available.QuadPart > kSpoolKeepsFreeBytes
                                   ? available.QuadPart - kSpoolKeepsFreeBytes
                                   : 0;
        spoolLimitBytes_ = std::max<uint64_t>(backlog + spare, 1);
        spoolLimitCheckedAt_ = taken;
    }
    return offline_ ? std::max(spoolLimitBytes_, kOfflineSpoolMinimumBytes) : spoolLimitBytes_;
}

// Everything the destination has not confirmed goes into the spool, also a write that is under way: a replay then needs
// nothing but the spool and the beginning of the file.
bool ResilientOutputSink::StartSpoolLocked(SpoolReason reason, const char* operation, DWORD error) {
    if (!NoteSpoolPlace(stagingPath_, spoolPath_, options_.spoolDirectory) || !spool_.Create(spoolPath_, targetSize_)) {
        DLL_Log("[OutputSpool] ERROR: Cannot create local spool '%s' (%s, targetError=%lu spoolError=%lu)",
                PathForLog(spoolPath_).c_str(), operation, static_cast<unsigned long>(error), GetLastError());
        RemoveSpoolForStaging(stagingPath_, options_.spoolDirectory);
        return false;
    }
    uint64_t behindInFlight = spool_.FirstRecord();
    for (const PendingWrite& write : pending_) {
        if (!spool_.Append(write.offset, write.bytes.data(), write.bytes.size(), logicalSize_)) {
            DLL_Log("[OutputSpool] ERROR: Cannot fill local spool '%s' (spoolError=%lu)", PathForLog(spoolPath_).c_str(),
                    GetLastError());
            spool_.Close();
            RemoveSpoolForStaging(stagingPath_, options_.spoolDirectory);
            return false;
        }
        if (frontInFlight_ && &write == &pending_.front())
            behindInFlight = spool_.End();
    }
    if (complete_)
        spool_.Finalize(logicalSize_);
    spoolCursor_ = behindInFlight;
    spoolPayloadBytes_ = pendingBytes_;
    spooling_ = true;
    usedSpool_ = true;
    spoolStartedMs_ = NowMs();
    if (reason == SpoolReason::kSlowTarget) {
        DLL_Log("[OutputSpool] '%s' is slower than the recording: %.1f MB wait for it. They and what follows are kept in "
                "the local spool '%s' (up to %.1f GB) and written while the recording goes on; nothing is lost",
                PathForLog(stagingPath_).c_str(), static_cast<double>(pendingBytes_) / kMiB,
                PathForLog(spoolPath_).c_str(), static_cast<double>(SpoolLimitLocked()) / kMiB / 1024.0);
    } else {
        DLL_Log("[OutputSpool] WARN: Target I/O '%s' on '%s' failed (error=%lu at baseOffset=%llu); failing over to local "
                "spool '%s'",
                operation, PathForLog(stagingPath_).c_str(), static_cast<unsigned long>(error),
                static_cast<unsigned long long>(targetSize_), PathForLog(spoolPath_).c_str());
    }
    if (frontInFlight_) {
        pending_.resize(1);
        pendingBytes_ = pending_.front().bytes.size();
    } else {
        pending_.clear();
        pendingBytes_ = 0;
    }
    return true;
}

void ResilientOutputSink::RetireSpoolLocked(Lock& lock) {
    lock.unlock();
    ArmTargetDeadline(kTargetFlushTimeoutMs);
    const bool flushed = (!options_.beforeRetireFlush || options_.beforeRetireFlush()) &&
                         FlushFileBuffers(targetHandle_) != FALSE;
    const DWORD error = GetLastError();
    ClearTargetDeadline();
    lock.lock();
    if (!flushed && !abandon_) {
        // A failed flush leaves everything the destination took since the spool began unconfirmed - also what the
        // muxer appended while the flush ran. Give the handle up and rewind to the durable spool base, so the whole
        // spool is written again once the destination is back.
        LoseTargetLocked("flush_target", error);
        return;
    }
    if (abandon_ || spoolCursor_ < spool_.End())
        return;  // stopped, or the muxer appended while the flush ran: the loop writes that first
    const uint64_t nowMs = NowMs();
    DLL_Log("[OutputSpool] '%s' has caught up: %.1f MB went through the local spool in %.1f s, at most %.1f MB waited",
            PathForLog(stagingPath_).c_str(), static_cast<double>(spoolPayloadBytes_) / kMiB,
            static_cast<double>(nowMs >= spoolStartedMs_ ? nowMs - spoolStartedMs_ : 0) / 1000.0,
            static_cast<double>(peakBacklogBytes_) / kMiB);
    spool_.Close();
    RemoveSpoolForStaging(stagingPath_, options_.spoolDirectory);
    spooling_ = false;
    spoolPayloadBytes_ = 0;
    spoolLimitBytes_ = 0;
    peakBacklogBytes_ = 0;
}

// --- The destination's thread -----------------------------------------------------------------------------------------

bool ResilientOutputSink::TargetHasWorkLocked() const {
    return !offline_ && (!pending_.empty() || spooling_);
}

bool ResilientOutputSink::ReconnectDueLocked() const {
    if (!offline_)
        return false;
    if (closing_)
        return !reconnectAtClose_;
    if (finalizePhase_ || spoolExhausted_ || options_.reconnectProbeIntervalMs == 0)
        return false;
    return NowMs() - lastReconnectMs_ >= options_.reconnectProbeIntervalMs;
}

void ResilientOutputSink::TargetLoop() {
    {
        HANDLE self = nullptr;
        if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &self, THREAD_TERMINATE, FALSE,
                            0)) {
            std::lock_guard<std::mutex> ioLock(targetIoMutex_);
            targetIoThread_ = self;
        } else {
            DLL_Log("[OutputSpool] WARNING: no handle to the output thread (error=%lu); a hung write cannot be cancelled",
                    GetLastError());
        }
    }
    Lock lock(mutex_);
    while (!abandon_ && error_ == 0) {
        if (TargetHasWorkLocked()) {
            working_ = true;
            WriteNextLocked(lock);
        } else if (ReconnectDueLocked()) {
            working_ = true;
            reconnectAtClose_ = closing_;
            ReconnectLocked(lock);
        } else if (closing_) {
            break;
        } else {
            working_ = false;
            changed_.notify_all();
            if (offline_)
                changed_.wait_for(lock, kWaitSlice);
            else
                changed_.wait(lock);
        }
    }
    if (SlowMuxWriteReport rest; slowWrites_.TakeRest(&rest))
        LogSlowTargetLocked(rest);
    if (targetHandle_ != INVALID_HANDLE_VALUE)
        CloseHandle(std::exchange(targetHandle_, INVALID_HANDLE_VALUE));
    {
        std::lock_guard<std::mutex> ioLock(targetIoMutex_);
        if (targetIoThread_)
            CloseHandle(std::exchange(targetIoThread_, nullptr));
    }
    working_ = false;
    threadDone_ = true;
    changed_.notify_all();
}

// Hands the destination the next write, from memory or from the spool. The lock is not held meanwhile.
void ResilientOutputSink::WriteNextLocked(Lock& lock) {
    const bool fromMemory = !pending_.empty();
    if (!fromMemory && spoolCursor_ >= spool_.End()) {
        RetireSpoolLocked(lock);
        return;
    }
    SpoolBatch batch;
    bool readable = true;
    DWORD error = ERROR_SUCCESS;
    bool written = false;
    const uint64_t startUs = MuxSteadyNowUs();
    if (fromMemory) {
        frontInFlight_ = true;
        const PendingWrite& front = pending_.front();  // stays where it is: only this thread removes the front
        batch.targetOffset = front.offset;
        lock.unlock();
        written = WriteTarget(front.offset, front.bytes, &error);
        lock.lock();
        frontInFlight_ = false;
    } else {
        const uint64_t cursor = spoolCursor_;
        const uint64_t end = spool_.End();
        lock.unlock();
        readable = spool_.Read(cursor, end, kTargetWriteBytes, &batch);
        written = readable && WriteTarget(batch.targetOffset, batch.bytes, &error);
        lock.lock();
    }
    const uint64_t bytes = fromMemory ? pending_.front().bytes.size() : batch.bytes.size();
    ObserveTargetWriteLocked(MuxSteadyNowUs() - startUs, bytes);
    if (abandon_)
        return;
    if (!readable) {
        DLL_Log("[OutputSpool] ERROR: cannot read the local spool '%s' back", PathForLog(spoolPath_).c_str());
        error_ = AVERROR(EIO);
        return;
    }
    if (!written) {
        LoseTargetLocked("write_target", error);
        return;
    }
    if (fromMemory) {
        pending_.pop_front();
        pendingBytes_ -= bytes;
    } else {
        spoolCursor_ = batch.nextCursor;
    }
    targetSize_ = std::max(targetSize_, batch.targetOffset + bytes);
    targetBytesWritten_ += bytes;
    ++targetSteps_;
    if (spooling_ && !closing_ && spoolCursor_ < spool_.End() &&
        spoolCursor_ - spool_.FirstRecord() >= options_.spoolGiveBackBytes) {
        GiveBackSpoolSpaceLocked(lock);
    }
    changed_.notify_all();
}

// What the destination has for sure need not stay on the local disk.
void ResilientOutputSink::GiveBackSpoolSpaceLocked(Lock& lock) {
    const uint64_t cursor = spoolCursor_;
    const uint64_t size = targetSize_;
    lock.unlock();
    ArmTargetDeadline(kTargetFlushTimeoutMs, true);
    const bool flushed = FlushFileBuffers(targetHandle_) != FALSE;
    const DWORD error = GetLastError();
    ClearTargetDeadline();
    lock.lock();
    if (abandon_ || (!flushed && closing_))
        return;  // Close breaks the flush off: the spool goes as a whole in a moment
    if (!flushed)
        LoseTargetLocked("flush_target", error);
    else if (!spool_.DiscardFront(cursor, size))
        DLL_Log("[OutputSpool] WARN: cannot shorten the local spool (error=%lu); it keeps growing", GetLastError());
}

bool ResilientOutputSink::WriteTarget(uint64_t offset, const std::vector<uint8_t>& bytes, DWORD* error) {
    if (options_.beforeTargetWrite)
        options_.beforeTargetWrite();
    ArmTargetDeadline(kTargetIoTimeoutMs);
    const bool written = file_io::WriteAllAt(targetHandle_, offset, bytes.data(), bytes.size());
    *error = written ? ERROR_SUCCESS : GetLastError();
    ClearTargetDeadline();
    return written;
}

// The handle is given up. What the destination had taken since the spool began may be lost with it, so it gets the
// whole spool again once it is back.
void ResilientOutputSink::LoseTargetLocked(const char* operation, DWORD error) {
    if (targetHandle_ != INVALID_HANDLE_VALUE)
        CloseHandle(std::exchange(targetHandle_, INVALID_HANDLE_VALUE));
    offline_ = true;
    ++targetSteps_;
    lastReconnectMs_ = NowMs();
    if (!spooling_) {
        if (!StartSpoolLocked(SpoolReason::kLostTarget, operation, error))
            error_ = AVERROR(EIO);
    } else {
        DLL_Log("[OutputSpool] WARN: Target I/O '%s' on '%s' failed (error=%lu); %.1f MB stay in the local spool until it "
                "is back",
                operation, PathForLog(stagingPath_).c_str(), static_cast<unsigned long>(error),
                static_cast<double>(spool_.End() - spool_.FirstRecord()) / kMiB);
    }
    pending_.clear();
    pendingBytes_ = 0;
    if (spool_.IsOpen()) {
        spoolCursor_ = spool_.FirstRecord();
        targetSize_ = spool_.BaseFileSize();
    }
    // The transfer into the spool or the rewind can already have filled it to its limit, without another append.
    if (!spoolExhausted_ && spooling_ && SpoolBacklogLocked() >= SpoolLimitLocked())
        spoolExhausted_ = true;
    changed_.notify_all();
}

void ResilientOutputSink::ReconnectLocked(Lock& lock) {
    const uint64_t base = spool_.BaseFileSize();
    lock.unlock();
    ArmTargetDeadline(kTargetIoTimeoutMs);
    HANDLE target = OpenTarget(stagingPath_);
    LARGE_INTEGER size{};
    bool usable = target != INVALID_HANDLE_VALUE && GetFileSizeEx(target, &size) &&
                  static_cast<uint64_t>(size.QuadPart) >= base;
    if (usable && static_cast<uint64_t>(size.QuadPart) > base)
        usable = file_io::SetFileSize(target, base);
    const DWORD error = usable ? ERROR_SUCCESS : GetLastError();
    ClearTargetDeadline();
    lock.lock();
    ++targetSteps_;
    lastReconnectMs_ = NowMs();
    if (!usable) {
        if (target != INVALID_HANDLE_VALUE)
            CloseHandle(target);
        if (closing_) {
            DLL_Log("[OutputSpool] '%s' is still unreachable (error=%lu, size=%lld, needed=%llu)",
                    PathForLog(stagingPath_).c_str(), static_cast<unsigned long>(error),
                    static_cast<long long>(size.QuadPart), static_cast<unsigned long long>(base));
        }
        return;
    }
    targetHandle_ = target;
    offline_ = false;
    DLL_Log("[OutputSpool] '%s' is reachable again; writing %.1f MB from the local spool to it",
            PathForLog(stagingPath_).c_str(), static_cast<double>(SpoolBacklogLocked()) / kMiB);
    changed_.notify_all();
}

void ResilientOutputSink::ObserveTargetWriteLocked(uint64_t elapsedUs, uint64_t bytes) {
    SlowMuxWriteReport report;
    if (slowWrites_.Observe(elapsedUs, bytes, GetTickCount64(), &report))
        LogSlowTargetLocked(report);
}

void ResilientOutputSink::LogSlowTargetLocked(const SlowMuxWriteReport& report) const {
    DLL_Log("[OutputSpool] Output target paused: %u write(s) took %.0f ms or more%s, %.1f ms in total, longest %.1f ms for "
            "%.1f MB. Nothing is lost, %.1f MB wait %s",
            report.writes, static_cast<double>(kSlowMuxWriteThresholdUs) / 1000.0,
            report.firstReport ? "" : " since the last report", static_cast<double>(report.blockedUs) / 1000.0,
            static_cast<double>(report.longestUs) / 1000.0, static_cast<double>(report.longestFileBytes) / kMiB,
            static_cast<double>(spooling_ ? SpoolBacklogLocked() : pendingBytes_) / kMiB,
            spooling_ ? "in the local spool" : "in memory");
}

// --- Deadline of the destination --------------------------------------------------------------------------------------

void ResilientOutputSink::ArmTargetDeadline(uint64_t timeoutMs, bool flush) {
    const uint64_t deadline = NowMs() + timeoutMs;
    std::lock_guard<std::mutex> ioLock(targetIoMutex_);
    targetIoDeadlineMs_ = deadline;
    targetIoTimeoutMs_ = timeoutMs;
    targetIoIsFlush_ = flush;
}

void ResilientOutputSink::ClearTargetDeadline() {
    std::lock_guard<std::mutex> ioLock(targetIoMutex_);
    targetIoDeadlineMs_ = 0;
    targetIoIsFlush_ = false;
}

// Arm and Clear take the same lock, so what is cancelled here is the operation that was judged.
uint64_t ResilientOutputSink::CancelTargetIo(CancelWhat what, uint64_t nowMs) {
    std::lock_guard<std::mutex> ioLock(targetIoMutex_);
    const bool expired = what == CancelWhat::kExpired && nowMs >= targetIoDeadlineMs_;
    if (!targetIoThread_ || targetIoDeadlineMs_ == 0 ||
        !(expired || what == CancelWhat::kAnything || (what == CancelWhat::kFlush && targetIoIsFlush_))) {
        return 0;
    }
    if (!CancelSynchronousIo(targetIoThread_) || !expired)
        return 0;
    return nowMs - targetIoDeadlineMs_ + targetIoTimeoutMs_;
}

void ResilientOutputSink::GiveUpExpiredTargetIo() {
    if (const uint64_t waitedMs = CancelTargetIo(CancelWhat::kExpired, NowMs())) {
        DLL_Log("[OutputSpool] WARN: '%s' did not answer for %llu ms; the write is given up and the destination is opened "
                "again",
                PathForLog(stagingPath_).c_str(), static_cast<unsigned long long>(waitedMs));
    }
}

// --- The end ----------------------------------------------------------------------------------------------------------

int ResilientOutputSink::Close(AVIOContext** pbInOut) {
    if (!IsOpen()) {
        FreeAvioContext(pbInOut);
        return 0;
    }
    EnterFinalizePhase();
    int flushError = 0;
    if (AVIOContext* pb = (pbInOut && *pbInOut) ? *pbInOut : avioCtx_) {
        if (options_.onRefreshDeadline)
            options_.onRefreshDeadline();
        avio_flush(pb);
        flushError = pb->error;
    }
    FreeAvioContext(pbInOut);

    Lock lock(mutex_);
    complete_ = flushError >= 0;
    // First of all: from here on recovery can finish the file, whatever happens to this process.
    if (spooling_ && complete_)
        spool_.Finalize(logicalSize_);
    closing_ = true;
    changed_.notify_all();
    while (!threadDone_) {
        lock.unlock();
        CancelTargetIo(CancelWhat::kFlush);
        lock.lock();
        WaitForTargetLocked(lock);
    }
    lock.unlock();
    targetThread_.join();
    lock.lock();
    open_ = false;
    pendingSpool_ = spooling_;
    if (flushError >= 0 && error_ != 0 && !spooling_)
        flushError = error_;
    if (pendingSpool_) {
        spool_.Close();
        DLL_Log("[OutputSpool] WARN: '%s' did not take the whole recording; the local spool '%s' (%llu bytes) is kept for "
                "automatic recovery",
                PathForLog(stagingPath_).c_str(), PathForLog(spoolPath_).c_str(),
                static_cast<unsigned long long>(spoolPayloadBytes_));
    }
    return flushError < 0 ? flushError : 0;
}

void ResilientOutputSink::Discard(AVIOContext** pbInOut) noexcept {
    Reset(pbInOut, true);
}

void ResilientOutputSink::StopTargetThread() noexcept {
    if (!targetThread_.joinable())
        return;
    {
        Lock lock(mutex_);
        abandon_ = true;
    }
    changed_.notify_all();
    for (bool done = false; !done;) {
        CancelTargetIo(CancelWhat::kAnything);
        Lock lock(mutex_);
        done = changed_.wait_for(lock, kWaitSlice, [this] { return threadDone_; });
    }
    targetThread_.join();
}

void ResilientOutputSink::Reset(AVIOContext** pbInOut, bool discardPendingSpool) noexcept {
    FreeAvioContext(pbInOut);
    StopTargetThread();
    Lock lock(mutex_);
    spool_.Close();
    if (targetHandle_ != INVALID_HANDLE_VALUE)
        CloseHandle(std::exchange(targetHandle_, INVALID_HANDLE_VALUE));
    // Close handed a pending spool to recording recovery. Only an explicit cancellation may delete it;
    // destroying or reusing the writer releases resources without taking that ownership back.
    if (!spoolPath_.empty() && (!pendingSpool_ || discardPendingSpool))
        RemoveSpoolForStaging(stagingPath_, options_.spoolDirectory);
    spoolPath_.clear();
    pending_.clear();
    pendingBytes_ = 0;
    open_ = false;
    spooling_ = false;
    pendingSpool_ = false;
}

void ResilientOutputSink::FreeAvioContext(AVIOContext** pbInOut) noexcept {
    AVIOContext* pb = (pbInOut && *pbInOut) ? *pbInOut : avioCtx_;
    if (pb) {
        av_free(pb->buffer);
        pb->buffer = nullptr;
        avio_context_free(&pb);
    }
    if (pbInOut)
        *pbInOut = nullptr;
    avioCtx_ = nullptr;
}

// --- What the owner may ask -------------------------------------------------------------------------------------------

bool ResilientOutputSink::WaitUntilTargetIdle(uint32_t timeoutMs) {
    Lock lock(mutex_);
    return changed_.wait_for(lock, std::chrono::milliseconds(timeoutMs), [this] {
        return threadDone_ || error_ != 0 || (!working_ && !TargetHasWorkLocked() && !ReconnectDueLocked());
    });
}

bool ResilientOutputSink::IsOpen() const noexcept {
    Lock lock(mutex_);
    return open_;
}

bool ResilientOutputSink::IsSpooling() const noexcept {
    Lock lock(mutex_);
    return spooling_;
}

bool ResilientOutputSink::UsedSpool() const noexcept {
    Lock lock(mutex_);
    return usedSpool_;
}

bool ResilientOutputSink::SpoolExhausted() const noexcept {
    Lock lock(mutex_);
    return spoolExhausted_;
}

bool ResilientOutputSink::HasPendingSpool() const noexcept {
    Lock lock(mutex_);
    return pendingSpool_;
}

uint64_t ResilientOutputSink::BacklogBytes() const noexcept {
    Lock lock(mutex_);
    return spooling_ ? SpoolBacklogLocked() : pendingBytes_;
}

uint64_t ResilientOutputSink::SpooledPayloadBytes() const noexcept {
    Lock lock(mutex_);
    return spoolPayloadBytes_;
}

}  // namespace ce::mux
