#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "audio_packet.h"
#include "common/config/application_profile.h"

// The machine the engine's audio runs on: its output and input devices, and its clock. The engine's routing, timeline,
// mixing and encoding never reach past this interface, so a simulation with its own devices and its own time
// (tests/audio_device_simulation.h) runs the very same code as a recording.

namespace ce::av_sync {
struct LatencyChannelBlock;
}  // namespace ce::av_sync

namespace ce::audio {

// Captures one endpoint and queues its records until they are read.
class EndpointCapture {
public:
    virtual ~EndpointCapture() = default;

    // `deviceId`: an endpoint id or friendly name; empty follows the Windows default of the flow. Loopback records
    // what an output plays, otherwise an input device. An absent device is not a failure: the capture runs without
    // one and takes it up when it arrives.
    virtual bool Start(const std::string& deviceId, bool isLoopback) = 0;
    virtual void Stop(bool discardPendingPackets = true) = 0;

    virtual bool GetNextPacket(AudioPacket& packet) = 0;
    virtual size_t PendingPacketCount() = 0;

    // Whether an endpoint is being recorded right now.
    virtual bool HasLiveDevice() const = 0;
    // Spans without a live endpoint since Start: none was available, or one was lost and not re-acquired at once.
    virtual uint32_t GetDeviceUnavailableEpisodes() const = 0;
};

// Captures what one program plays, on whichever output it plays.
class ProgramCapture {
public:
    virtual ~ProgramCapture() = default;

    // The format packets arrive in; call before a start.
    virtual void SetRequestedFormat(int sampleRate, int channels, uint32_t channelMask) = 0;
    virtual bool StartByPID(unsigned long processId) = 0;
    // Waits for the program when it is not running yet, and follows it when it is started again.
    virtual bool StartByName(const std::string& processName, const std::vector<WhitelistEntry>& exclusions) = 0;
    virtual void Stop(bool discardPendingPackets = true) = 0;

    virtual bool GetNextPacket(AudioPacket& packet) = 0;
    virtual size_t PendingPacketCount() = 0;

    virtual bool IsCapturing() const = 0;
    virtual uint64_t GetQueueOverrunPacketCount() const = 0;
    virtual uint64_t GetQueueOverrunFrameCount() const = 0;
    // The packet stream broke in a way that cannot be trusted any more; the recording must not go on as if it were whole.
    virtual bool HasIntegrityFailure() const = 0;
    virtual uint32_t GetTransportStatus() const = 0;
};

class AudioBackend {
public:
    virtual ~AudioBackend() = default;

    virtual std::unique_ptr<EndpointCapture> CreateEndpointCapture() = 0;
    // `workerHostPath`: the executable that hosts the capture's worker process; empty uses this process's own.
    virtual std::unique_ptr<ProgramCapture> CreateProgramCapture(const std::wstring& workerHostPath) = 0;

    // The mix format of an endpoint, for sizing a track before anything is captured. An absent device answers with the
    // default's format.
    virtual bool ProbeMixFormat(const std::string& deviceId, bool isLoopback, AudioPacket* format) = 0;

    // The name Windows shows for the endpoint `deviceId` means right now; empty when it is absent.
    virtual std::string EndpointName(const std::string& deviceId, bool isLoopback) = 0;

    // Which endpoint `deviceId` means right now, as AudioPacket::endpointKey tells them apart; 0 when it is absent.
    virtual uint64_t EndpointKey(const std::string& deviceId, bool isLoopback) = 0;

    // The ids of the outputs a program is playing on right now, by its name or, without one, by its process.
    virtual std::vector<std::string> OutputsOfProgram(const std::string& processName, uint32_t processId) = 0;

    // How late the loopback of an output delivers what it plays (audio_latency_probe.h), in milliseconds; not positive when
    // that cannot be found out. Remembered for the session; an output it has not seen plays a near-inaudible marker for
    // up to a second. Gives up early once `cancel` is set.
    virtual double MeasureOutputDelayMs(uint64_t endpointKey, const std::atomic<bool>& cancel) = 0;

    // Now on the clock packets are stamped with (AudioPacket::qpcPosition), in 100-ns units.
    virtual int64_t NowQpc100ns() const = 0;
};

// The real machine: WASAPI endpoints and the performance counter.
// `latencies`: where the session keeps its outputs' delays (common/ipc/av_sync_latency_channel.h), or null. It
// outlives the backend.
std::unique_ptr<AudioBackend> CreateWasapiAudioBackend(ce::av_sync::LatencyChannelBlock* latencies = nullptr);

}  // namespace ce::audio
