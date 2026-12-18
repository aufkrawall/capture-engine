#include "audio_backend.h"

#include <windows.h>

#include "audio_capture.h"
#include "audio_time_utils.h"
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
