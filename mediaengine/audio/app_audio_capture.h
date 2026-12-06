#pragma once

#include <audioclient.h>
#include <mmdeviceapi.h>
#include <windows.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// Include for AudioPacket definition
#include "audio_capture.h"
#include "audio_recovery_policy.h"
#include "common/logging/log_meter.h"
#include "process_audio_session_monitor.h"
#include "process_tree_selection.h"

/**
 * Per-application audio capture using Windows 10/11 process loopback API.
 *
 * Captures audio from a specific process using ActivateAudioInterfaceAsync
 * with AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK.
 *
 * Features:
 * - Capture by process ID or process name
 * - Auto-detect when target process starts (for name-based capture)
 * - Works with audio that started before capture began
 * - Graceful handling when target process exits
 *
 * Requirements: Windows 10 build 20348+ or Windows 11
 */
class AppAudioCapture {
public:
    AppAudioCapture();
    ~AppAudioCapture();

    // Non-copyable
    AppAudioCapture(const AppAudioCapture&) = delete;
    AppAudioCapture& operator=(const AppAudioCapture&) = delete;

    /**
     * Start capturing audio from a specific process by PID.
     * @param processId Target process ID
     * @return true if capture started successfully
     */
    bool StartByPID(DWORD processId);

    /**
     * Start capturing audio from a process by name.
     * Will monitor for the process and start capture when found.
     * @param processName Process name (e.g., "chrome.exe")
     * @return true if monitoring started (capture may start later)
     */
    bool StartByName(const std::string& processName, const std::vector<WhitelistEntry>& exclusions = {});

    /**
     * Stop capturing and monitoring.
     */
    void Stop(bool discardPendingPackets = true);

    /**
     * Get next available audio packet.
     * @param packet Output packet (queued storage is moved into it)
     * @return true if packet was available
     */
    bool GetNextPacket(AudioPacket& packet);

    // Drop any queued packets without stopping capture.
    void DiscardPendingPackets();

    size_t PendingPacketCount();
    HANDLE GetPacketReadyEvent() const {
        return packetReadyEvent_;
    }

    uint64_t GetQueueOverrunPacketCount() const {
        return queueOverrunPackets.load(std::memory_order_relaxed);
    }

    uint64_t GetQueueOverrunFrameCount() const {
        return queueOverrunFrames.load(std::memory_order_relaxed);
    }

    void SetRequestedFormat(int sampleRate, int channels, uint32_t channelMask);

    /**
     * Check if currently capturing audio.
     */
    bool IsCapturing() const {
        return isCapturing.load();
    }

    /**
     * Check if monitoring for a process (name-based mode).
     */
    bool IsMonitoring() const {
        return isMonitoring.load();
    }

    /**
     * Get the current target process ID (0 if not capturing).
     */
    DWORD GetTargetPID() const {
        return targetPID.load();
    }

    bool IsWorkerRecycleRequested() const {
        return workerRecycleRequested.load(std::memory_order_acquire);
    }

    /**
     * Get the target process name (empty if PID-based).
     */
    const std::string& GetTargetProcessName() const {
        return targetProcessName;
    }

    /**
     * Check if per-process audio loopback is supported on this Windows version.
     * @return true if Windows 10 build 20348+ or Windows 11
     */
    static bool IsSupported();

private:
    // Allow a couple of seconds of capture jitter before we have to drop the
    // oldest queued audio packet.
    static constexpr size_t kMaxQueuedPackets = 256;

    // Internal activation handler (implements
    // IActivateAudioInterfaceCompletionHandler)
    class ActivationHandler;
    class CaptureApartment;
    bool RetainCaptureApartment();

    // Initialize capture for the given PID (called internally)
    bool InitializeCaptureForPID(DWORD pid);
    // Activate + initialize + start a process-loopback client for pid, leaving
    // pAudioClient/pCaptureClient/pwfx ready. Does NOT launch the capture thread,
    // so it is reusable for both first start and mid-stream re-activation.
    // Polling/autoconvert is the primary process-loopback contract. Event mode
    // remains an initialization fallback when allowEventDriven is true.
    bool ActivateClientForPID(DWORD pid, bool allowEventDriven);
    // Release the current (dead) client and re-activate a fresh one in place,
    // keeping the capture thread, queue, and downstream track alive. Used by the
    // capture loop on a fatal stream error or a silent stall.
    bool ReactivateClientForPID(DWORD pid, bool allowEventDriven);
    bool ActivateAudioInterfaceForPID(DWORD pid, IAudioClient** audioClient);
    bool StartCaptureThreadForCurrentClient();
    bool QueueCaptureEpochMarker(AudioPacketRecordType recordType, uint64_t epoch, const char* reason);
    bool BeginAsyncStartForPID(DWORD pid);
    void FinalizePendingAsyncStart();

    // Stops and releases the process-loopback client on the calling thread (the only one using it then), frees pwfx
    // and resets the stream fields. Shared by CleanupCapture() and ReactivateClientForPID().
    void ReleaseClientInterfaces();

    // Cleanup capture resources
    void CleanupCapture();

    // Audio capture loop (runs in captureThread)
    void CaptureLoop();
    // Called by the capture thread before draining audio after session activity.
    bool HandleSessionActivity(bool activationQualified);

    // Process monitoring loop (runs in monitorThread for name-based capture)
    void ProcessMonitorLoop();

    // Resolve the largest same-name process tree. Windows audio-session
    // notifications are matched against this root and all of its descendants.
    static ce::process_loopback::ProcessNameSelection FindProcessByName(
        const std::string& name, const std::vector<WhitelistEntry>& exclusions, bool logSelection = true);

    // Check if a process is still running
    static ce::process_loopback::ProcessLivenessStatus ProbeProcessLiveness(DWORD pid, DWORD* outOpenError = nullptr);
    static bool IsProcessRunning(DWORD pid);

    // Audio client and capture interfaces
    std::shared_ptr<CaptureApartment> captureApartment_;
    IAudioClient* pAudioClient = nullptr;
    IAudioCaptureClient* pCaptureClient = nullptr;
    WAVEFORMATEX* pwfx = nullptr;
    DWORD activeStreamFlags = 0;
    uint64_t releasedClients_ = 0;  // process-loopback clients stopped and released (logged rate-limited)
    uint64_t streamLatency100ns = 0;
    uint64_t defaultDevicePeriod100ns = 0;
    uint64_t minDevicePeriod100ns = 0;
    uint32_t bufferFrameCount = 0;
    int requestedSampleRate = 48000;
    int requestedChannels = 2;
    uint32_t requestedChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;

    // Mid-recording stream re-activation policy (device-invalidation + silent stall).
    ce::audio::StreamRecoveryConfig recoveryConfig_;
    ce::process_loopback::ProcessAudioSessionMonitor audioSessionMonitor_;
    std::atomic<uint64_t> activationAudioSessionGeneration_{0};
    std::atomic<bool> activationHadObservedTargetSession_{false};

    // Target process info
    std::atomic<DWORD> targetPID{0};
    std::string targetProcessName;
    std::vector<WhitelistEntry> processExclusions_;
    ce::log_meter::ChangeGate selectionDeferredLog_{30000};

    // State flags
    std::atomic<bool> isCapturing{false};
    std::atomic<bool> isMonitoring{false};
    std::atomic<bool> shouldStop{false};
    std::atomic<bool> workerRecycleRequested{false};

    // Threads
    std::thread captureThread;
    std::thread monitorThread;

    // Packet queue
    std::mutex queueMutex;
    std::deque<AudioPacket> packetQueue;
    std::atomic<uint64_t> queueOverrunPackets{0};
    std::atomic<uint64_t> queueOverrunFrames{0};
    // Incremented after every successful process-loopback activation. Packets carry
    // this epoch so downstream routes can distinguish a restarted/re-activated app
    // stream from an ordinary packet gap without racing the monitor thread.
    std::atomic<uint64_t> captureEpoch{0};

    std::mutex startMutex;
    std::future<bool> pendingStartFuture;
    std::atomic<bool> asyncStartInProgress{false};
    std::atomic<bool> startPendingResult{false};
    std::atomic<bool> startPendingValid{false};

    HANDLE captureEvent_ = nullptr;
    HANDLE stopEvent_ = nullptr;
    HANDLE packetReadyEvent_ = nullptr;
};
