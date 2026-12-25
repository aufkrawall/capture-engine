// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/webui/webui_audio_levels.h"

#include <windows.h>

#include <audioclient.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <future>
#include <mutex>
#include <system_error>
#include <thread>
#include <utility>

#include "frontend/agent/agent_paths.h"
#include "frontend/agent/discovery_sources.h"

namespace ce::frontend::webui {
namespace {

// Windows' IAudioMeterInformation. The toolchain's endpointvolume.h names the interface without declaring it.
struct AudioMeter : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetPeakValue(float* peak) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetMeteringChannelCount(UINT* channels) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetChannelsPeakValues(UINT32 channels, float* peaks) = 0;
    virtual HRESULT STDMETHODCALLTYPE QueryHardwareSupport(DWORD* support) = 0;

protected:
    ~AudioMeter() = default;  // released, never deleted
};
// KSDATAFORMAT_SUBTYPE_IEEE_FLOAT, defined here because the header's definition needs a library.
constexpr GUID kFloatSamples = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
constexpr GUID kAudioMeterId = {0xC02216F6, 0x8C67, 0x4B5B, {0x9D, 0x00, 0xD0, 0x08, 0xE7, 0x3E, 0x00, 0x64}};

// The reference an interface pointer holds.
template <class Interface>
class Com {
public:
    Com() = default;
    ~Com() { Release(); }
    Com(Com&& other) noexcept : pointer_(std::exchange(other.pointer_, nullptr)) {}
    Com(const Com&) = delete;
    Com& operator=(const Com&) = delete;

    Interface* get() const { return pointer_; }
    Interface* operator->() const { return pointer_; }
    Interface& operator*() const { return *pointer_; }
    explicit operator bool() const { return pointer_ != nullptr; }
    // For a call that hands out a reference.
    Interface** Out() {
        Release();
        return &pointer_;
    }
    void** OutVoid() { return reinterpret_cast<void**>(Out()); }

private:
    void Release() {
        if (Interface* const pointer = std::exchange(pointer_, nullptr))
            pointer->Release();
    }
    Interface* pointer_ = nullptr;
};

class ComApartment {
public:
    ComApartment() : owned_(SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {}
    ~ComApartment() {
        if (owned_)
            CoUninitialize();
    }
    ComApartment(const ComApartment&) = delete;
    ComApartment& operator=(const ComApartment&) = delete;

private:
    bool owned_ = false;
};

Com<IMMDeviceEnumerator> CreateEnumerator() {
    Com<IMMDeviceEnumerator> enumerator;
    CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                     enumerator.OutVoid());  // stays empty when it fails
    return enumerator;
}

std::string IdOf(IMMDevice* device) {
    LPWSTR id = nullptr;
    if (!device || FAILED(device->GetId(&id)) || !id)
        return {};
    std::string text = agent::Utf8FromWide(id);
    CoTaskMemFree(id);
    return text;
}

std::string DefaultId(IMMDeviceEnumerator* enumerator, EDataFlow flow, ERole role) {
    Com<IMMDevice> device;
    return SUCCEEDED(enumerator->GetDefaultAudioEndpoint(flow, role, device.Out())) ? IdOf(device.get()) : std::string();
}

float MeteredPeak(IMMDevice* device) {
    Com<AudioMeter> meter;
    float peak = 0.0f;
    if (FAILED(device->Activate(kAudioMeterId, CLSCTX_ALL, nullptr, meter.OutVoid())) ||
        !meter || FAILED(meter->GetPeakValue(&peak)))
        return 0.0f;
    return peak;
}

// The loudest sample of a packet in the format shared streams use; anything else counts as silence.
float PacketPeak(const BYTE* data, UINT32 frames, const WAVEFORMATEX& format) {
    const bool isFloat =
        format.wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
        (format.wFormatTag == WAVE_FORMAT_EXTENSIBLE &&
         format.cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX) &&
         IsEqualGUID(reinterpret_cast<const WAVEFORMATEXTENSIBLE&>(format).SubFormat, kFloatSamples));
    if (!isFloat || format.wBitsPerSample != 32)
        return 0.0f;
    const float* samples = reinterpret_cast<const float*>(data);
    float peak = 0.0f;
    for (size_t index = 0; index < static_cast<size_t>(frames) * format.nChannels; ++index)
        peak = (std::max)(peak, std::abs(samples[index]));
    return peak;
}

}  // namespace

// One microphone, recorded by a thread of its own that owns every interface and ends by itself after the test's time.
class AudioLevelMeter::Microphone {
public:
    explicit Microphone(std::string id) : id_(std::move(id)), stop_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
    ~Microphone() {
        End();
        if (stop_)
            CloseHandle(stop_);
    }
    Microphone(const Microphone&) = delete;
    Microphone& operator=(const Microphone&) = delete;

    ListenOutcome Start() {
        if (!stop_)
            return ListenOutcome::Failed;
        std::promise<ListenOutcome> opened;
        std::future<ListenOutcome> outcome = opened.get_future();
        try {
            thread_ = std::thread([this, opened = std::move(opened)]() mutable { Run(std::move(opened)); });
        } catch (const std::system_error&) {
            return ListenOutcome::Failed;
        }
        return outcome.get();
    }

    // Closes the microphone. One thread at a time.
    void End() {
        if (stop_)
            SetEvent(stop_);
        if (thread_.joinable())
            thread_.join();
    }

    // The loudest sample since the last call; nothing once the test is over or when it listens to another device.
    std::optional<float> TakePeak(const std::string& id) {
        if (!listening_.load(std::memory_order_acquire) || id != id_)
            return std::nullopt;
        return peak_.exchange(0.0f, std::memory_order_acq_rel);
    }

private:
    static ListenOutcome OutcomeOf(HRESULT hr) {
        return hr == E_ACCESSDENIED ? ListenOutcome::Denied : ListenOutcome::Failed;
    }

    void Run(std::promise<ListenOutcome> opened) {
        SetThreadDescription(GetCurrentThread(), L"CE microphone test");
        const ComApartment apartment;
        const auto enumerator = CreateEnumerator();
        Com<IMMDevice> device;
        Com<IMMEndpoint> endpoint;
        EDataFlow flow = eRender;
        DWORD state = 0;
        std::wstring id;
        if (!enumerator) {
            opened.set_value(ListenOutcome::Failed);
            return;
        }
        if (!agent::Utf8ToWide(id_, id) || FAILED(enumerator->GetDevice(id.c_str(), device.Out())) || !device ||
            FAILED(device->GetState(&state)) || state != DEVICE_STATE_ACTIVE ||
            FAILED(device->QueryInterface(__uuidof(IMMEndpoint), endpoint.OutVoid())) ||
            FAILED(endpoint->GetDataFlow(&flow)) || flow != eCapture) {
            opened.set_value(ListenOutcome::UnknownDevice);
            return;
        }
        Com<IAudioClient> client;
        Com<IAudioCaptureClient> capture;
        WAVEFORMATEX* format = nullptr;
        constexpr REFERENCE_TIME kBuffer = 2'000'000;  // 200 ms
        HRESULT hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, client.OutVoid());
        if (SUCCEEDED(hr))
            hr = client->GetMixFormat(&format);
        if (SUCCEEDED(hr))
            hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, kBuffer, 0, format, nullptr);
        if (SUCCEEDED(hr))
            hr = client->GetService(__uuidof(IAudioCaptureClient), capture.OutVoid());
        if (SUCCEEDED(hr))
            hr = client->Start();
        if (FAILED(hr)) {
            CoTaskMemFree(format);
            opened.set_value(OutcomeOf(hr));
            return;
        }
        listening_.store(true, std::memory_order_release);
        opened.set_value(ListenOutcome::Listening);
        const ULONGLONG end = GetTickCount64() + kMicrophoneTestSeconds * 1000ULL;
        constexpr DWORD kPollMs = 20;
        while (GetTickCount64() < end && WaitForSingleObject(stop_, kPollMs) == WAIT_TIMEOUT && Drain(*capture, *format)) {
        }
        listening_.store(false, std::memory_order_release);
        client->Stop();
        CoTaskMemFree(format);
    }

    bool Drain(IAudioCaptureClient& capture, const WAVEFORMATEX& format) {
        for (;;) {
            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            const HRESULT hr = capture.GetBuffer(&data, &frames, &flags, nullptr, nullptr);
            if (hr == AUDCLNT_S_BUFFER_EMPTY)
                return true;
            if (FAILED(hr))
                return false;  // unplugged
            const float peak = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 ? 0.0f : PacketPeak(data, frames, format);
            float seen = peak_.load(std::memory_order_relaxed);
            while (peak > seen && !peak_.compare_exchange_weak(seen, peak, std::memory_order_acq_rel)) {
            }
            capture.ReleaseBuffer(frames);
        }
    }

    const std::string id_;
    HANDLE stop_ = nullptr;
    std::atomic<bool> listening_{false};
    std::atomic<float> peak_{0.0f};
    std::thread thread_;
};

AudioLevelMeter::AudioLevelMeter() = default;
AudioLevelMeter::~AudioLevelMeter() = default;

AudioLevels AudioLevelMeter::Read() {
    std::shared_ptr<Microphone> microphone;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        microphone = microphone_;
    }
    AudioLevels levels;
    const ComApartment apartment;
    const auto enumerator = CreateEnumerator();
    if (!enumerator)
        return levels;
    for (const EDataFlow flow : {eRender, eCapture}) {
        const std::string console = DefaultId(enumerator.get(), flow, eConsole);
        const std::string communications = DefaultId(enumerator.get(), flow, eCommunications);
        Com<IMMDeviceCollection> devices;
        UINT count = 0;
        if (FAILED(enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, devices.Out())) || !devices ||
            FAILED(devices->GetCount(&count)))
            return levels;
        for (UINT index = 0; index < count; ++index) {
            Com<IMMDevice> device;
            if (FAILED(devices->Item(index, device.Out())))
                continue;
            AudioLevelEntry entry;
            entry.id = IdOf(device.get());
            if (entry.id.empty())
                continue;
            entry.capture = flow == eCapture;
            entry.is_default = entry.id == console;
            entry.is_communications = entry.id == communications;
            const std::optional<float> heard = microphone ? microphone->TakePeak(entry.id) : std::nullopt;
            const float peak = heard ? *heard : MeteredPeak(device.get());
            // The meter of a microphone nobody records stands at zero, which is no statement about the microphone.
            if (!entry.capture || heard || peak > 0.0f)
                entry.level = LevelOfPeak(peak);
            levels.endpoints.push_back(std::move(entry));
        }
    }
    levels.available = true;
    return levels;
}

ListenOutcome AudioLevelMeter::Listen(std::string_view id) {
    // Opening or closing a microphone can take seconds, as when a Bluetooth headset changes to call quality. The levels
    // go on being read meanwhile.
    const std::lock_guard<std::mutex> order(listenMutex_);
    std::shared_ptr<Microphone> before;
    {
        const std::lock_guard<std::mutex> lock(mutex_);
        before = std::move(microphone_);
    }
    if (before)
        before->End();
    if (id.empty())
        return ListenOutcome::Stopped;
    auto microphone = std::make_shared<Microphone>(std::string(id));
    const ListenOutcome outcome = microphone->Start();
    if (outcome == ListenOutcome::Listening) {
        const std::lock_guard<std::mutex> lock(mutex_);
        microphone_ = std::move(microphone);
    }
    return outcome;
}

}  // namespace ce::frontend::webui
