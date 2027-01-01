// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

#include <windows.h>

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "mux_invariants.h"
#include "mux_queue_pressure.h"
#include "output_spool.h"

struct AVIOContext;

namespace ce::mux {

// What waits in memory before the local disk is used: a few seconds of a high bitrate, so that an ordinary pause of a
// network drive never touches the disk.
inline constexpr uint64_t kDefaultMemoryBacklogBytes = 64ull * 1024ull * 1024ull;
// Free space the spool leaves on its disk, which is normally the one Windows runs from.
inline constexpr uint64_t kSpoolKeepsFreeBytes = 10ull * 1024ull * 1024ull * 1024ull;
// What an unreachable destination may put on a disk that is nearly full: without it the recording would end at once.
inline constexpr uint64_t kOfflineSpoolMinimumBytes = 2ull * 1024ull * 1024ull * 1024ull;
inline constexpr uint64_t kDefaultFinalizeSpoolReserveBytes = 64ull * 1024ull * 1024ull;  // for flush + trailer
// How much the destination takes before the spool gives its disk space back. Each time the destination is flushed.
inline constexpr uint64_t kSpoolGiveBackBytes = 256ull * 1024ull * 1024ull;
inline constexpr uint64_t kTargetReconnectProbeIntervalMs = 5000ull;
// One write to the destination that takes longer counts as a lost destination.
inline constexpr uint64_t kTargetIoTimeoutMs = 30000ull;

struct ResilientOutputSinkOptions {
    std::filesystem::path spoolDirectory;  // empty -> SpoolDirectoryForThisUser(); recovery looks here
    std::filesystem::path chosenSpoolFolder;  // where the user wants the spool; empty or unusable -> spoolDirectory
    // False: a destination that is only slow gets no spool, the muxer waits. A lost one still does, because the
    // recording would end otherwise.
    bool spoolForSlowTarget = true;
    uint64_t memoryBacklogBytes = kDefaultMemoryBacklogBytes;
    uint64_t maxLiveSpoolBytes = 0;  // 0 -> what the disk can spare
    uint64_t finalizeReserveBytes = kDefaultFinalizeSpoolReserveBytes;
    uint64_t spoolGiveBackBytes = kSpoolGiveBackBytes;
    uint64_t reconnectProbeIntervalMs = kTargetReconnectProbeIntervalMs;  // 0 -> only once more, at Close
    // A spool on the destination's own disk would slow it down further, so a slow destination gets none there. Tests,
    // which have one disk, allow it.
    bool spoolOnTargetVolume = false;
    std::function<uint64_t()> nowMs;  // empty -> GetTickCount64; any thread
    // On the thread that writes: it is still being served, although it waits.
    std::function<void()> onRefreshDeadline;
    // On the thread in Close: the destination took more of the file, or was lost or found again.
    // Now also on the muxer's thread while it waits in WritePacket: Stop() waits as long as the destination advances.
    std::function<void()> onDrainProgress;
    std::function<bool()> isAbortRequested;
    // On the destination's thread, before each write to it.
    std::function<void()> beforeTargetWrite;
    // On the destination's thread, before the flush that retires the spool. False fails the flush with
    // GetLastError(), like a drive that stops answering in the middle of it.
    std::function<bool()> beforeRetireFlush;
};

// Seekable AVIO output sink for local recordings. A thread of its own writes to the destination, so a destination that
// pauses never holds up the muxer: what it has not taken yet waits in memory, and beyond that in a local spool that is
// emptied while the recording goes on. A destination that fails (a network share that drops the open handle) is opened
// again and gets everything it is missing. Only when the local disk is full too does a write wait.
// Design and rules: llm-wiki/recording-output-paths.md "Slow and lost destinations".
class ResilientOutputSink {
public:
    using Options = ResilientOutputSinkOptions;

    ResilientOutputSink() = default;
    ~ResilientOutputSink();

    ResilientOutputSink(const ResilientOutputSink&) = delete;
    ResilientOutputSink& operator=(const ResilientOutputSink&) = delete;

    int Open(const std::filesystem::path& stagingPath, AVIOContext** pbOut, Options options = {});
    void EnterFinalizePhase() noexcept;
    // Waits until the destination has the whole file. When it is lost, the finalized spool is left to recording recovery.
    int Close(AVIOContext** pbInOut);
    // Explicit cancellation, including a pending spool that Close otherwise leaves to recording recovery.
    void Discard(AVIOContext** pbInOut = nullptr) noexcept;

    // True once the destination's thread has nothing it can do before the next write or reconnect attempt is due.
    bool WaitUntilTargetIdle(uint32_t timeoutMs);

    bool IsOpen() const noexcept;
    bool IsSpooling() const noexcept;
    bool UsedSpool() const noexcept;
    // The destination is lost and the local disk cannot take more: the recording has to end.
    bool SpoolExhausted() const noexcept;
    bool HasPendingSpool() const noexcept;
    // What waits for the destination now.
    uint64_t BacklogBytes() const noexcept;
    uint64_t SpooledPayloadBytes() const noexcept;

private:
    struct PendingWrite {
        uint64_t offset = 0;
        std::vector<uint8_t> bytes;
    };
    enum class SpoolReason { kSlowTarget, kLostTarget };
    using Lock = std::unique_lock<std::mutex>;

    static int AvioWritePacket(void* opaque, const uint8_t* buf, int bufSize);
    static int64_t AvioSeek(void* opaque, int64_t offset, int whence);
    int WritePacket(const uint8_t* buf, int bufSize);
    int64_t Seek(int64_t offset, int whence);

    uint64_t NowMs() const;
    uint64_t SpoolBacklogLocked() const;
    uint64_t SpoolLimitLocked();
    bool StartSpoolLocked(SpoolReason reason, const char* operation, DWORD error);
    bool WaitForTargetLocked(Lock& lock);
    void ResetStateLocked();

    void TargetLoop();
    bool TargetHasWorkLocked() const;
    bool ReconnectDueLocked() const;
    void WriteNextLocked(Lock& lock);
    void ReconnectLocked(Lock& lock);
    void LoseTargetLocked(const char* operation, DWORD error);
    void GiveBackSpoolSpaceLocked(Lock& lock);
    // Caught up with the spool: flushes the destination before it goes - a network drive confirms a write into its
    // cache, and the spool is the tail's only copy until the flush reaches storage. Close does not break this flush
    // off; a failed one loses the destination instead, and the spool stays for the replay.
    void RetireSpoolLocked(Lock& lock);
    bool WriteTarget(uint64_t offset, const std::vector<uint8_t>& bytes, DWORD* error);
    void ObserveTargetWriteLocked(uint64_t elapsedUs, uint64_t bytes);
    void LogSlowTargetLocked(const SlowMuxWriteReport& report) const;

    void ArmTargetDeadline(uint64_t timeoutMs, bool flush = false);
    void ClearTargetDeadline();
    enum class CancelWhat { kExpired, kFlush, kAnything };
    // How long an operation cancelled as expired had taken, else 0. Only kExpired needs the time.
    uint64_t CancelTargetIo(CancelWhat what, uint64_t nowMs = 0);
    void GiveUpExpiredTargetIo();
    void StopTargetThread() noexcept;
    void Reset(AVIOContext** pbInOut, bool discardPendingSpool) noexcept;
    void FreeAvioContext(AVIOContext** pbInOut) noexcept;

    // Set by Open, before the thread starts.
    std::filesystem::path stagingPath_;
    std::filesystem::path spoolPath_;
    Options options_;
    bool spoolForSlowTarget_ = false;
    AVIOContext* avioCtx_ = nullptr;

    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::deque<PendingWrite> pending_;  // while spooling only the write in flight, if it began in memory
    bool frontInFlight_ = false;
    uint64_t pendingBytes_ = 0;
    LiveSpool spool_;
    uint64_t spoolCursor_ = 0;       // the next record the destination gets
    uint64_t spoolPayloadBytes_ = 0;  // everything this spool took
    uint64_t spoolLimitBytes_ = 0;
    uint64_t spoolLimitCheckedAt_ = 0;
    uint64_t spoolStartedMs_ = 0;
    uint64_t peakBacklogBytes_ = 0;
    uint64_t position_ = 0;
    uint64_t logicalSize_ = 0;
    uint64_t targetSize_ = 0;  // what the destination holds of the file, without a gap
    uint64_t targetBytesWritten_ = 0;
    uint64_t targetSteps_ = 0;  // writes, losses and returns of the destination
    uint64_t drainProgressSteps_ = 0;  // what onDrainProgress has been told about
    uint64_t lastReconnectMs_ = 0;
    int error_ = 0;
    bool open_ = false;
    bool spooling_ = false;
    bool usedSpool_ = false;
    bool offline_ = false;
    bool reconnectAtClose_ = false;
    bool finalizePhase_ = false;
    bool closing_ = false;
    bool complete_ = false;  // Close flushed everything the muxer wrote
    bool abandon_ = false;
    bool threadDone_ = true;
    bool working_ = false;
    bool spoolExhausted_ = false;
    bool pendingSpool_ = false;
    SlowMuxWriteLog slowWrites_;

    HANDLE targetHandle_ = INVALID_HANDLE_VALUE;  // the destination's thread, once it runs
    std::thread targetThread_;
    std::mutex targetIoMutex_;
    HANDLE targetIoThread_ = nullptr;
    uint64_t targetIoDeadlineMs_ = 0;
    uint64_t targetIoTimeoutMs_ = 0;
    bool targetIoIsFlush_ = false;
};

}  // namespace ce::mux
