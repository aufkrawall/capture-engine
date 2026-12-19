#pragma once

// Ends Windows capture objects on a thread of their own, so nobody has to wait for Windows.
//
// GraphicsCaptureSession.Close() is a COM call into another Windows process, and on Windows 10 it sometimes never
// returns (user report 2026-12-19; the same hang with its stack: github.com/robmikh/Win32CaptureSample/issues/65).
// Made on the thread that stops a recording it took everything with it: the file was never finalized, the yellow
// capture border stayed, and CaptureEngine could not be closed because it waits for its media helper.

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace ce::wgc {

class BackgroundClose {
public:
    using Work = std::function<void()>;
    struct Unfinished {
        std::string what;
        uint64_t elapsedMs = 0;
    };

    BackgroundClose();
    ~BackgroundClose();
    BackgroundClose(const BackgroundClose&) = delete;
    BackgroundClose& operator=(const BackgroundClose&) = delete;

    // Runs `work` once on a thread of its own in the multithreaded apartment and returns at once; any thread, any
    // apartment. It counts as finished after the work and everything it owned are gone. Only when no thread can be
    // started does it run on the calling thread.
    void Begin(const char* what, Work work) noexcept;

    // Waits up to timeoutMs for everything begun so far and returns what is still running. That counts as stuck from
    // then on and no later call waits for it again.
    std::vector<Unfinished> Finish(unsigned long timeoutMs);

    // Something a Finish gave up on is still running.
    bool HasStuck() const;

    struct Shared;

private:
    std::shared_ptr<Shared> shared_;  // each running thread holds its own reference
};

// The process-wide one, used by every Windows Graphics Capture session.
BackgroundClose& SystemCaptureClose();

// For the end of a media session, whose recording is complete by then: gives the closes begun so far timeoutMs, then
// logs each one that is stuck and calls `writeDump` (may be empty) once. Returns true when none is.
bool FinishCaptureCloses(BackgroundClose& closes, unsigned long timeoutMs, const std::function<bool()>& writeDump);

}  // namespace ce::wgc
