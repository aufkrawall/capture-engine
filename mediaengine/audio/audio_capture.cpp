#include "audio_capture_internal.h"
#include "endpoint_lookup.h"
#include "mediaengine/engine/mediaengine_handles.h"

    // NOLINTNEXTLINE(bugprone-throwing-static-initialization) - __uuidof resolves to a compile-time constant GUID
const IID IID_IAudioClient = __uuidof(IAudioClient);

    // NOLINTNEXTLINE(bugprone-throwing-static-initialization) - __uuidof resolves to a compile-time constant GUID
const IID IID_IAudioCaptureClient = __uuidof(IAudioCaptureClient);

AudioCapture::AudioCapture()
    : pEnumerator(NULL),
      pDevice(NULL),
      pAudioClient(NULL),
      pCaptureClient(NULL),
      pwfx(NULL),
      isCapturing(false) {}

AudioCapture::~AudioCapture() {
    Stop();

    if (captureEvent_) {
        CloseHandle(captureEvent_);
        captureEvent_ = nullptr;
    }
}

bool AudioCapture::ProbeMixFormat(const std::string& deviceId, bool isLoopback, AudioPacket* format) {
    if (!format) {
        return false;
    }

    *format = {};
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    const bool coInitNeedsUninitialize = SUCCEEDED(hr);
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) {
        DLL_Log("[AudioCapture] ProbeMixFormat CoInitializeEx failed: 0x%x", hr);
        return false;
    }

    IMMDeviceEnumerator* enumerator = nullptr;
    IMMDevice* device = nullptr;
    IAudioClient* audioClient = nullptr;
    WAVEFORMATEX* waveFormat = nullptr;
    const EDataFlow dataFlow = isLoopback ? eRender : eCapture;

    auto cleanup = [&]() {
        if (waveFormat) {
            CoTaskMemFree(waveFormat);
        }
        if (audioClient) {
            audioClient->Release();
        }
        if (device) {
            device->Release();
        }
        if (enumerator) {
            enumerator->Release();
        }
        if (coInitNeedsUninitialize) {
            CoUninitialize();
        }
    };

    hr = CoCreateInstance(audio_capture_CLSID_MMDeviceEnumerator, NULL, CLSCTX_ALL, audio_capture_IID_IMMDeviceEnumerator,
                          reinterpret_cast<void**>(&enumerator));
    if (FAILED(hr) || !enumerator) {
        DLL_Log("[AudioCapture] ProbeMixFormat CoCreateInstance failed: 0x%x", hr);
        cleanup();
        return false;
    }

    device = ce::audio::FindEndpoint(enumerator, deviceId, dataFlow);
    if (!device)
        device = ce::audio::FindEndpoint(enumerator, "", dataFlow);
    if (!device) {
        DLL_Log("[AudioCapture] ProbeMixFormat found no endpoint for %s", deviceId.empty() ? "default" : deviceId.c_str());
        cleanup();
        return false;
    }

    hr = device->Activate(IID_IAudioClient, CLSCTX_ALL, NULL, reinterpret_cast<void**>(&audioClient));
    if (FAILED(hr) || !audioClient) {
        DLL_Log("[AudioCapture] ProbeMixFormat Activate failed: 0x%x", hr);
        cleanup();
        return false;
    }

    hr = audioClient->GetMixFormat(&waveFormat);
    if (FAILED(hr) || !waveFormat) {
        DLL_Log("[AudioCapture] ProbeMixFormat GetMixFormat failed: 0x%x", hr);
        cleanup();
        return false;
    }

    FillPacketFormatFromWaveFormat(waveFormat, format);
    DLL_Log("[AudioCapture] ProbeMixFormat: device=%s loopback=%d channels=%d rate=%d bits=%d mask=0x%x",
            deviceId.empty() ? "default" : deviceId.c_str(), isLoopback ? 1 : 0, format->channels, format->sampleRate,
            format->bitsPerSample, format->channelMask);
    cleanup();
    return true;
}

bool AudioCapture::Start(const std::string& deviceId, bool isLoopback) {
    DLL_Log("[AudioCapture] Start called: deviceId=%s loopback=%d", deviceId.empty() ? "default" : deviceId.c_str(),
            isLoopback);

    // Start is restart-safe: never overwrite a live/joinable worker. COM state is
    // worker-owned and a joined worker has already released every interface.
    if (isCapturing.load(std::memory_order_acquire) || captureThread.joinable()) {
        DLL_Log("[AudioCapture] Cleaning up previous capture state before restart");
        Stop(true);
    }

    isLoopback_ = isLoopback;
    deviceId_ = deviceId;  // Remembered so CaptureLoop can re-resolve after device invalidation.
    followedRole_ = ce::audio::FollowedRole(deviceId);
    streamLatency100ns_ = 0;
    deviceUnavailableEpisodes_.store(0, std::memory_order_release);
    deviceLive_.store(false, std::memory_order_release);
    // Clear any stale packets from previous session
    {
        std::lock_guard<std::mutex> lock(queueMutex);
        packetQueue.clear();
    }

    {
        std::lock_guard<std::mutex> lock(startupMutex_);
        startupComplete_ = false;
        startupSucceeded_ = false;
    }

    // Publish the run request before launching the worker. CaptureLoop owns COM,
    // endpoint resolution, GetService, Start, reactivation and final Release.
    isCapturing.store(true, std::memory_order_release);
    try {
        captureThread = std::thread(WithInheritedLogRoute([this] { CaptureLoop(); }));
    } catch (const std::exception& error) {
        DLL_Log("[AudioCapture] Failed to create capture thread: %s", error.what());
        isCapturing.store(false, std::memory_order_release);
        CompleteStartup(false);
        return false;
    }

    bool startupSucceeded = false;
    {
        std::unique_lock<std::mutex> lock(startupMutex_);
        startupCv_.wait(lock, [this]() { return startupComplete_; });
        startupSucceeded = startupSucceeded_;
    }

    if (!startupSucceeded) {
        DLL_Log("[AudioCapture] Worker initialization failed; joining cleanly");
        Stop(true);
        return false;
    }

    return true;
}

void AudioCapture::CompleteStartup(bool succeeded) {
    {
        std::lock_guard<std::mutex> lock(startupMutex_);
        startupSucceeded_ = succeeded;
        startupComplete_ = true;
    }
    startupCv_.notify_all();
}

bool AudioCapture::ResolveCaptureDevice() {
    pDevice = ce::audio::FindEndpoint(pEnumerator, deviceId_, isLoopback_ ? eRender : eCapture);
    if (!pDevice) {
        // A source that names a device records that device or nothing: never the Windows default in its place. It waits
        // (silence, reported), and the device's arrival retries it.
        DLL_Log("[AudioCapture] %s device '%s' is not available; waiting for it", isLoopback_ ? "Output" : "Input",
                deviceId_.empty() ? "default" : deviceId_.c_str());
        return false;
    }
    // Which physical device a "default" source is: the logs otherwise only say "default".
    deviceName_ = ce::audio::EndpointFriendlyName(pDevice);
    endpointKey_ = 0;
    LPWSTR endpointId = nullptr;
    if (SUCCEEDED(pDevice->GetId(&endpointId)) && endpointId) {
        endpointKey_ = AudioEndpointKey(endpointId);
        CoTaskMemFree(endpointId);
    }
    DLL_Log("[AudioCapture] Endpoint resolved: '%s' (%s)", deviceName_.empty() ? "?" : deviceName_.c_str(),
            isLoopback_ ? "render loopback" : "capture");
    return true;
}

void AudioCapture::ReleaseActiveClientOnWorkerThread(bool releaseDevice) {
    // Do not call IAudioClient::Stop here. Releasing the interfaces tears down
    // the session without entering the Windows AudioSes loopback Stop cleanup
    // path that has crashed in field dumps. Most importantly, GetService and
    // this Release execute on the same worker thread for every client lifetime.
    const DWORD currentThreadId = GetCurrentThreadId();
    if (workerThreadId_ == 0 || workerThreadId_ != currentThreadId) {
        DLL_Log(
            "[AudioCapture] ERROR: refusing cross-thread WASAPI release (ownerThread=%lu currentThread=%lu client=%p)",
            static_cast<unsigned long>(workerThreadId_), static_cast<unsigned long>(currentThreadId), pCaptureClient);
        return;
    }

    if (pCaptureClient) {
        pCaptureClient->Release();
        pCaptureClient = NULL;
    }
    if (pAudioClient) {
        pAudioClient->Release();
        pAudioClient = NULL;
    }
    if (pwfx) {
        CoTaskMemFree(pwfx);
        pwfx = NULL;
    }
    if (releaseDevice && pDevice) {
        pDevice->Release();
        pDevice = NULL;
    }
    activeStreamFlags = 0;
    streamLatency100ns_ = 0;
    defaultDevicePeriod100ns_ = 0;
    minDevicePeriod100ns_ = 0;
    bufferFrameCount_ = 0;
}

void AudioCapture::ReleaseAllInterfacesOnWorkerThread() {
    ReleaseActiveClientOnWorkerThread(true);
    UnregisterEndpointListenerOnWorker();
    if (pEnumerator) {
        pEnumerator->Release();
        pEnumerator = NULL;
    }
}

bool AudioCapture::ActivateAndStartClientOnDevice() {
    HRESULT hr;
    const bool isLoopback = isLoopback_;

    if (!pDevice) {
        DLL_Log("[AudioCapture] Cannot activate a client without a resolved endpoint");
        return false;
    }

    if (!captureEvent_) {
        captureEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!captureEvent_) {
            DLL_Log("[AudioCapture] CreateEventW failed: 0x%lx, falling back to polling mode", GetLastError());
        }
    }

    auto activateAndInitializeClient = [&](DWORD streamFlags) -> HRESULT {
        ReleaseActiveClientOnWorkerThread(false);

        HRESULT initHr = pDevice->Activate(IID_IAudioClient, CLSCTX_ALL, NULL, (void**)&pAudioClient);
        if (FAILED(initHr)) {
            DLL_Log("[AudioCapture] Activate IAudioClient failed: 0x%x", initHr);
            return initHr;
        }

        initHr = pAudioClient->GetMixFormat(&pwfx);
        if (FAILED(initHr)) {
            DLL_Log("[AudioCapture] GetMixFormat failed: 0x%x", initHr);
            return initHr;
        }

        return pAudioClient->Initialize(AUDCLNT_SHAREMODE_SHARED, streamFlags, 10000000, 0, pwfx, NULL);
    };

    // LOOPBACK flag only applies to render devices (system audio capture)
    // For capture devices (microphone), we don't use LOOPBACK.
    const DWORD baseFlags = isLoopback ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0;
    DWORD flags = baseFlags;
    if (captureEvent_) {
        flags |= AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
    }

    hr = activateAndInitializeClient(flags);  // 1 sec buffer
    if (FAILED(hr)) {
        if ((flags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK) == 0) {
            DLL_Log("[AudioCapture] Initialize failed: 0x%x (flags=0x%x)", hr, flags);
            ReleaseActiveClientOnWorkerThread(false);
            return false;
        }
        DLL_Log("[AudioCapture] Initialize with event callback failed: 0x%x (flags=0x%x), retrying polling mode", hr,
                flags);
        flags = baseFlags;
        hr = activateAndInitializeClient(flags);
        if (FAILED(hr)) {
            DLL_Log("[AudioCapture] Polling Initialize failed: 0x%x (flags=0x%x)", hr, flags);
            ReleaseActiveClientOnWorkerThread(false);
            return false;
        }
    }
    activeStreamFlags = flags;

    if ((activeStreamFlags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK) != 0 && captureEvent_) {
        ResetEvent(captureEvent_);
        hr = pAudioClient->SetEventHandle(captureEvent_);
        if (FAILED(hr)) {
            DLL_Log("[AudioCapture] SetEventHandle failed: 0x%x, reverting to polling", hr);
            flags = baseFlags;
            hr = activateAndInitializeClient(flags);
            if (FAILED(hr)) {
                DLL_Log("[AudioCapture] Polling reinitialize failed after SetEventHandle error: 0x%x", hr);
                ReleaseActiveClientOnWorkerThread(false);
                return false;
            }
            activeStreamFlags = flags;
        }
    }

    // Query telemetry from the final client. SetEventHandle fallback creates a
    // fresh polling client, so values queried before it would describe a discarded
    // interface and potentially a different buffer size.
    REFERENCE_TIME streamLatency = 0;
    hr = pAudioClient->GetStreamLatency(&streamLatency);
    if (SUCCEEDED(hr)) {
        streamLatency100ns_ = static_cast<uint64_t>(std::max<REFERENCE_TIME>(0, streamLatency));
    } else if (hr == E_NOTIMPL) {
        DLL_Log("[AudioCapture] GetStreamLatency is not implemented for this capture client; continuing without "
                "client-reported latency");
        streamLatency100ns_ = 0;
    } else {
        DLL_Log("[AudioCapture] GetStreamLatency unavailable: 0x%x; continuing without client-reported latency", hr);
        streamLatency100ns_ = 0;
    }
    REFERENCE_TIME defaultPeriod = 0;
    REFERENCE_TIME minPeriod = 0;
    if (SUCCEEDED(pAudioClient->GetDevicePeriod(&defaultPeriod, &minPeriod))) {
        defaultDevicePeriod100ns_ = static_cast<uint64_t>(std::max<REFERENCE_TIME>(0, defaultPeriod));
        minDevicePeriod100ns_ = static_cast<uint64_t>(std::max<REFERENCE_TIME>(0, minPeriod));
    } else {
        defaultDevicePeriod100ns_ = 0;
        minDevicePeriod100ns_ = 0;
    }
    UINT32 bufferFrames = 0;
    bufferFrameCount_ = SUCCEEDED(pAudioClient->GetBufferSize(&bufferFrames)) ? bufferFrames : 0;

    hr = pAudioClient->GetService(IID_IAudioCaptureClient, (void**)&pCaptureClient);
    if (FAILED(hr) || !pCaptureClient) {
        DLL_Log("[AudioCapture] GetService(IAudioCaptureClient) failed: 0x%x", hr);
        ReleaseActiveClientOnWorkerThread(false);
        return false;
    }

    hr = pAudioClient->Start();
    if (FAILED(hr)) {
        DLL_Log("[AudioCapture] pAudioClient->Start() failed: 0x%x", hr);
        // GetService succeeded, so release its interface here on this same
        // worker before reporting startup/reactivation failure. A later retry
        // must always start from a null capture client.
        ReleaseActiveClientOnWorkerThread(false);
        return false;
    }

    const uint64_t activatedEpoch = captureEpoch_.fetch_add(1, std::memory_order_acq_rel) + 1;
    {
        std::lock_guard<std::mutex> lock(queueMutex);
        AudioPacket epochStart;
        epochStart.captureEpoch = activatedEpoch;
        epochStart.endpointKey = endpointKey_;
        epochStart.recordType = AudioPacketRecordType::EpochStart;
        packetQueue.emplace_back(std::move(epochStart));
    }

    const uint64_t bufferDurationUs =
        (pwfx->nSamplesPerSec > 0)
            ? (static_cast<uint64_t>(bufferFrameCount_) * 1000000ull) / static_cast<uint64_t>(pwfx->nSamplesPerSec)
            : 0;
    DLL_Log(
        "[AudioCapture] Started: epoch=%llu channels=%d rate=%d bits=%d streamLatency=%lluus loopback=%d "
        "devicePeriod=%lluus minPeriod=%lluus bufferFrames=%u bufferDur=%lluus "
        "(latency routed via video content delay, not audio advance)",
        static_cast<unsigned long long>(activatedEpoch), pwfx->nChannels, pwfx->nSamplesPerSec, pwfx->wBitsPerSample,
        static_cast<unsigned long long>(streamLatency100ns_ / 10), isLoopback_ ? 1 : 0,
        static_cast<unsigned long long>(defaultDevicePeriod100ns_ / 10),
        static_cast<unsigned long long>(minDevicePeriod100ns_ / 10), bufferFrameCount_,
        static_cast<unsigned long long>(bufferDurationUs));
    DLL_Log("[AudioCapture] Capture mode: %s",
            (activeStreamFlags & AUDCLNT_STREAMFLAGS_EVENTCALLBACK) != 0 ? "event-driven" : "polling");

    return true;
}

bool AudioCapture::ReactivateClient() {
    // Endpoint capture/loopback: releasing the interfaces (without IAudioClient::Stop())
    // is safe — only Stop() trips the AudioSes CLoopbackMixer crash. Re-resolve the
    // endpoint because a device-invalidation usually means the default/target device
    // changed underneath us. The capture thread and packet queue stay alive.
    ReleaseActiveClientOnWorkerThread(true);

    if (!pEnumerator || !isCapturing.load(std::memory_order_acquire)) {
        return false;
    }
    if (!ResolveCaptureDevice()) {
        return false;
    }
    if (!isCapturing.load(std::memory_order_acquire)) {
        DLL_Log("[AudioCapture] Re-activation cancelled after endpoint resolution");
        ReleaseActiveClientOnWorkerThread(true);
        return false;
    }
    if (!ActivateAndStartClientOnDevice()) {
        // ActivateAndStartClientOnDevice already clears partial client state.
        // Leave pCaptureClient null so the capture loop can retry reactivation.
        DLL_Log("[AudioCapture] Re-activation left no live capture client; retry remains armed");
        return false;
    }
    if (!isCapturing.load(std::memory_order_acquire)) {
        DLL_Log("[AudioCapture] Re-activation cancelled after client activation");
        ReleaseActiveClientOnWorkerThread(true);
        return false;
    }
    return true;
}

void AudioCapture::Stop(bool discardPendingPackets) {
    isCapturing.store(false, std::memory_order_release);
    if (captureEvent_) {
        SetEvent(captureEvent_);
    }
    {
        // Wait for an already-started reactivation to finish, or win the gate
        // before the worker can start one. attemptReactivate rechecks
        // isCapturing while holding this same gate, so none can overlap join.
        std::lock_guard<std::mutex> reactivationGate(reactivationMutex_);
    }
    if (captureThread.joinable())
        captureThread.join();

    if (discardPendingPackets) {
        DiscardPendingPackets();
    }
    // The joined worker has released every COM/WASAPI interface. Stop only
    // touches non-COM session metadata on this control thread.
    isLoopback_ = false;
    deviceId_.clear();
    if (captureEvent_) {
        ResetEvent(captureEvent_);
    }

    if (pEnumerator || pDevice || pAudioClient || pCaptureClient || pwfx) {
        // This should be unreachable. Do not violate COM thread affinity by
        // releasing here; make the ownership regression visible in diagnostics.
        DLL_Log("[AudioCapture] ERROR: worker exited with unreleased WASAPI interfaces");
    }
}
