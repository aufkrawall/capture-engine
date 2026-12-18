#include "audio_backend.h"

#include <windows.h>

#include "audio_capture.h"
#include "audio_time_utils.h"
#include "common/platform/raii_helpers.h"
#include "endpoint_lookup.h"
#include "process_loopback_capture.h"

namespace ce::audio {
namespace {

class WasapiAudioBackend final : public AudioBackend {
public:
    WasapiAudioBackend() {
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
        const HRESULT apartment = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        std::string name;
        {
            ce::ComGuard<IMMDeviceEnumerator> enumerator;
            if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                           __uuidof(IMMDeviceEnumerator),
                                           reinterpret_cast<void**>(enumerator.put()))) &&
                enumerator) {
                ce::ComGuard<IMMDevice> device(
                    FindEndpoint(enumerator.get(), deviceId, isLoopback ? eRender : eCapture));
                name = EndpointFriendlyName(device.get());
            }
        }
        if (SUCCEEDED(apartment))
            CoUninitialize();
        return name;
    }

    int64_t NowQpc100ns() const override {
        LARGE_INTEGER now = {};
        if (qpcFrequency_ == 0 || !QueryPerformanceCounter(&now) || now.QuadPart < 0)
            return 0;
        return static_cast<int64_t>(RawQpcToHundredNanoseconds(static_cast<uint64_t>(now.QuadPart), qpcFrequency_));
    }

private:
    uint64_t qpcFrequency_ = 0;
};

}  // namespace

std::unique_ptr<AudioBackend> CreateWasapiAudioBackend() {
    return std::make_unique<WasapiAudioBackend>();
}

}  // namespace ce::audio
