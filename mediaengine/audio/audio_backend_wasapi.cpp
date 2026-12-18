#include "audio_backend.h"

#include <windows.h>

#include <algorithm>

#include "audio_capture.h"
#include "audio_latency_probe.h"
#include "audio_time_utils.h"
#include "common/platform/program_audio_sessions.h"
#include "common/platform/raii_helpers.h"
#include "endpoint_lookup.h"
#include "process_loopback_capture.h"

namespace ce::audio {
namespace {

uint64_t KeyOf(IMMDevice* device) {
    LPWSTR id = nullptr;
    if (!device || FAILED(device->GetId(&id)) || !id)
        return 0;
    const uint64_t key = AudioEndpointKey(id);
    CoTaskMemFree(id);
    return key;
}

class WasapiAudioBackend final : public AudioBackend {
public:
    explicit WasapiAudioBackend(ce::av_sync::LatencyChannelBlock* latencies) : latencies_(latencies) {
        LARGE_INTEGER frequency = {};
        if (QueryPerformanceFrequency(&frequency) && frequency.QuadPart > 0)
            qpcFrequency_ = static_cast<uint64_t>(frequency.QuadPart);
    }

    std::unique_ptr<EndpointCapture> CreateEndpointCapture() override {
        return std::make_unique<AudioCapture>();
    }

    std::unique_ptr<ProgramCapture> CreateProgramCapture(const std::wstring& workerHostPath) override {
        return std::make_unique<ProcessLoopbackCapture>(workerHostPath);
    }

    bool ProbeMixFormat(const std::string& deviceId, bool isLoopback, AudioPacket* format) override {
        return AudioCapture::ProbeMixFormat(deviceId, isLoopback, format);
    }

    std::string EndpointName(const std::string& deviceId, bool isLoopback) override {
        std::string name;
        WithEnumerator([&](IMMDeviceEnumerator* enumerator) {
            const ce::ComGuard<IMMDevice> device(FindEndpoint(enumerator, deviceId, isLoopback ? eRender : eCapture));
            name = EndpointFriendlyName(device.get());
        });
        return name;
    }

    uint64_t EndpointKey(const std::string& deviceId, bool isLoopback) override {
        uint64_t key = 0;
        WithEnumerator([&](IMMDeviceEnumerator* enumerator) {
            const ce::ComGuard<IMMDevice> device(FindEndpoint(enumerator, deviceId, isLoopback ? eRender : eCapture));
            key = KeyOf(device.get());
        });
        return key;
    }

    std::vector<std::string> OutputsOfProgram(const std::string& processName, uint32_t processId) override {
        std::vector<std::string> outputs;
        for (const ce::platform::ProgramSession& session : ce::platform::ReadProgramSessions()) {
            if (session.playing && ce::platform::IsSessionOf(session, processName, processId) &&
                std::find(outputs.begin(), outputs.end(), session.outputId) == outputs.end())
                outputs.push_back(session.outputId);
        }
        return outputs;
    }

    double MeasureOutputDelayMs(uint64_t endpointKey, const std::atomic<bool>& cancel) override {
        std::string id;
        WithEnumerator([&](IMMDeviceEnumerator* enumerator) {
            ce::ComGuard<IMMDeviceCollection> outputs;
            UINT count = 0;
            if (FAILED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, outputs.put())) || !outputs ||
                FAILED(outputs->GetCount(&count)))
                return;
            for (UINT index = 0; index < count && id.empty(); ++index) {
                ce::ComGuard<IMMDevice> device;
                if (SUCCEEDED(outputs->Item(index, device.put())) && KeyOf(device.get()) == endpointKey)
                    id = EndpointId(device.get());
            }
        });
        if (id.empty())
            return -1.0;
        const RenderLatencyProbeResult result = MeasureRenderEndpointLatency(id, latencies_, &cancel);
        return result.ok ? result.latencyMs : -1.0;
    }

    int64_t NowQpc100ns() const override {
        LARGE_INTEGER now = {};
        if (qpcFrequency_ == 0 || !QueryPerformanceCounter(&now) || now.QuadPart < 0)
            return 0;
        return static_cast<int64_t>(RawQpcToHundredNanoseconds(static_cast<uint64_t>(now.QuadPart), qpcFrequency_));
    }

private:
    template <typename Use>
    static void WithEnumerator(Use&& use) {
        const HRESULT apartment = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        {
            ce::ComGuard<IMMDeviceEnumerator> enumerator;
            if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                           __uuidof(IMMDeviceEnumerator),
                                           reinterpret_cast<void**>(enumerator.put()))) &&
                enumerator)
                use(enumerator.get());
        }
        if (SUCCEEDED(apartment))
            CoUninitialize();
    }

    ce::av_sync::LatencyChannelBlock* const latencies_;
    uint64_t qpcFrequency_ = 0;
};

}  // namespace

std::unique_ptr<AudioBackend> CreateWasapiAudioBackend(ce::av_sync::LatencyChannelBlock* latencies) {
    return std::make_unique<WasapiAudioBackend>(latencies);
}

}  // namespace ce::audio
