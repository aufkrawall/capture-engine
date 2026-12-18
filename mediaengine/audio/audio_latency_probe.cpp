#include "audio_latency_probe.h"

#include <audioclient.h>
#include <mmdeviceapi.h>
#include <windows.h>

#include <exception>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "common/ipc/av_sync_latency_channel.h"
#include "audio_time_utils.h"
#include "common/platform/raii_helpers.h"
#include "endpoint_lookup.h"
#include "mediaengine/engine/mediaengine.h"  // DLL_Log
#include "mediaengine/engine/mediaengine_handles.h"

// Render->loopback latency self-measurement (WASAPI orchestration). The pure DSP/cache/aggregation
// logic lives in audio_latency_probe.h and is unit-tested; this file only drives the audio hardware
// and is fail-safe (any failure / lack of consensus returns ok=false so the caller falls back to no
// correction rather than a guessed value). The endpoint latency is measured with SEVERAL
// independent shots and aggregated by median+consistency so a single noisy reading cannot
// over/under-correct - this is what lets the value be trusted automatically with no hand-set config.
// The usable value is cached only in process memory; no device latency file is written.

namespace ce::audio {
namespace {

    // NOLINTNEXTLINE(bugprone-throwing-static-initialization) - __uuidof resolves to a compile-time constant GUID
const CLSID kCLSID_MMDeviceEnumerator = __uuidof(MMDeviceEnumerator);
    // NOLINTNEXTLINE(bugprone-throwing-static-initialization) - __uuidof resolves to a compile-time constant GUID
const IID kIID_IMMDeviceEnumerator = __uuidof(IMMDeviceEnumerator);
    // NOLINTNEXTLINE(bugprone-throwing-static-initialization) - __uuidof resolves to a compile-time constant GUID
const IID kIID_IAudioClient = __uuidof(IAudioClient);
    // NOLINTNEXTLINE(bugprone-throwing-static-initialization) - __uuidof resolves to a compile-time constant GUID
const IID kIID_IAudioRenderClient = __uuidof(IAudioRenderClient);
    // NOLINTNEXTLINE(bugprone-throwing-static-initialization) - __uuidof resolves to a compile-time constant GUID
const IID kIID_IAudioCaptureClient = __uuidof(IAudioCaptureClient);
    // NOLINTNEXTLINE(bugprone-throwing-static-initialization) - __uuidof resolves to a compile-time constant GUID
const IID kIID_IAudioClock = __uuidof(IAudioClock);

constexpr REFERENCE_TIME kRefPerSec = 10000000;  // 100-ns units per second

// Probe robustness: take several independent shots and require a consensus.
constexpr int kProbeShots = 5;
constexpr int kProbeMinAgreeingShots = 3;
constexpr double kProbeMaxSpreadMs = 8.0;  // ~half a 60 fps frame; well within the A/V floor

std::mutex g_LatencyCacheMutex;
std::vector<LatencyCacheEntry> g_LatencyMemoryCache;
uint64_t NowQpc100ns() {
    LARGE_INTEGER freq = {};
    LARGE_INTEGER now = {};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    return RawQpcToHundredNanoseconds(static_cast<uint64_t>(now.QuadPart), static_cast<uint64_t>(freq.QuadPart));
}

template <typename T>
void SafeRelease(T*& p) {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

bool IsIEEEFloatFormat(const WAVEFORMATEX* wf) {
    if (!wf) {
        return false;
    }
    if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
        return true;
    }
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        const auto* wfex = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        // KSDATAFORMAT_SUBTYPE_IEEE_FLOAT {00000003-0000-0010-8000-00aa00389b71}
        const GUID& g = wfex->SubFormat;
        return g.Data1 == 0x00000003 && g.Data2 == 0x0000 && g.Data3 == 0x0010 && g.Data4[0] == 0x80 &&
               g.Data4[1] == 0x00 && g.Data4[2] == 0x00 && g.Data4[3] == 0xaa && g.Data4[4] == 0x00 &&
               g.Data4[5] == 0x38 && g.Data4[6] == 0x9b && g.Data4[7] == 0x71;
    }
    return false;
}

uint32_t ExtractChannelMask(const WAVEFORMATEX* wf) {
    if (!wf) {
        return 0;
    }
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        const auto* wfex = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        return static_cast<uint32_t>(wfex->dwChannelMask);
    }
    if (wf->nChannels == 1) {
        return SPEAKER_FRONT_CENTER;
    }
    if (wf->nChannels == 2) {
        return SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    }
    return 0;
}

// The id of the output each selector means right now, so that the default output and the device that is the default are
// one; empty where there is none.
std::vector<std::string> ResolveOutputs(const std::vector<std::string>& selectors) {
    std::vector<std::string> ids(selectors.size());
    const HRESULT apartment = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    {
        ce::ComGuard<IMMDeviceEnumerator> enumerator;
        if (SUCCEEDED(CoCreateInstance(kCLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL, kIID_IMMDeviceEnumerator,
                                       reinterpret_cast<void**>(enumerator.put()))) &&
            enumerator) {
            for (size_t index = 0; index < selectors.size(); ++index) {
                const ce::ComGuard<IMMDevice> device(FindEndpoint(enumerator.get(), selectors[index], eRender));
                ids[index] = EndpointId(device.get());
                if (ids[index].empty())
                    DLL_Log("[AVSyncProbe] no output to measure for '%s'",
                            selectors[index].empty() ? "default" : selectors[index].c_str());
            }
        }
    }
    if (SUCCEEDED(apartment))
        CoUninitialize();
    return ids;
}

// Returns "session" for a value carried over from an earlier media process through the inherited
// channel, "memory" for this process's own cache, or nullptr on a miss. The session channel is
// consulted second and folded into the process cache so repeated lookups stay local.
const char* LookupCache(const std::string& key, double* outMs, ce::av_sync::LatencyChannelBlock* channel) {
    {
        std::lock_guard<std::mutex> lock(g_LatencyCacheMutex);
        if (LookupLatencyCache(g_LatencyMemoryCache, key, outMs)) {
            return "memory";
        }
    }
    double channelMs = 0.0;
    if (!channel || !ce::av_sync::LookupLatencyChannel(*channel, key, &channelMs)) {
        return nullptr;
    }
    {
        std::lock_guard<std::mutex> lock(g_LatencyCacheMutex);
        UpsertLatencyCache(g_LatencyMemoryCache, key, channelMs);
    }
    if (outMs) {
        *outMs = channelMs;
    }
    return "session";
}

void StoreMemoryCache(const std::string& key, double latencyMs, ce::av_sync::LatencyChannelBlock* channel) {
    // Several endpoints are measured at once, so the lock covers the channel too: its writers must not overlap.
    std::lock_guard<std::mutex> lock(g_LatencyCacheMutex);
    UpsertLatencyCache(g_LatencyMemoryCache, key, latencyMs);
    // Publish to the session channel so the NEXT disposable media process starts warm. Best
    // effort: a failure only costs that process a re-probe.
    if (channel && !ce::av_sync::UpsertLatencyChannel(*channel, key, latencyMs)) {
        DLL_Log("[AVSyncProbe] sessionChannel=store_refused key=%s (the next recording re-probes)", key.c_str());
    }
}

size_t MemoryCacheEntryCount() {
    std::lock_guard<std::mutex> lock(g_LatencyCacheMutex);
    return g_LatencyMemoryCache.size();
}

// Downmix one interleaved float frame block to mono channel 0 (sufficient for narrowband
// detection; the marker is rendered into all channels).
void AppendMonoFromFloat(const float* interleaved, UINT32 frames, int channels, std::vector<float>& mono) {
    if (channels <= 0) {
        return;
    }
    for (UINT32 i = 0; i < frames; ++i) {
        mono.push_back(interleaved[static_cast<size_t>(i) * channels]);
    }
}

// One independent render->loopback latency measurement on `device`. Activates fresh render +
// loopback clients (an IAudioClient can only be Initialized once), plays the marker, captures the
// loopback, detects the marker center, and computes latency from the render Start() QPC to the
// loopback marker center = the full render pipeline latency (startup/priming + engine + endpoint ->
// loopback). This product-safe probe resolves the render-domain delay Windows often reports as 0.
// Visible audio/video stimulus remains a test-harness concern, not a startup calibration path.
// Returns false (no value) on any error/inconclusive condition. Releases all interfaces it creates.
bool MeasureOnceMs(IMMDevice* device, const WAVEFORMATEX* mixFormat, const ProbeMarkerSpec& spec, int sampleRate,
                   int channels, double* outMs) {
    const uint64_t shotStartQpc100ns = NowQpc100ns();
    IAudioClient* renderClient = nullptr;
    IAudioRenderClient* renderService = nullptr;
    IAudioClock* renderClock = nullptr;
    IAudioClient* loopbackClient = nullptr;
    IAudioCaptureClient* captureService = nullptr;
    bool renderStarted = false;
    bool loopbackStarted = false;

    auto shotCleanup = [&]() {
        if (renderClient && renderStarted) {
            renderClient->Stop();
        }
        if (loopbackClient && loopbackStarted) {
            loopbackClient->Stop();
        }
        SafeRelease(captureService);
        SafeRelease(loopbackClient);
        SafeRelease(renderClock);
        SafeRelease(renderService);
        SafeRelease(renderClient);
    };

    const REFERENCE_TIME bufferDuration = static_cast<REFERENCE_TIME>(kRefPerSec * 1.0);  // 1 s

    HRESULT hr = device->Activate(kIID_IAudioClient, CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&renderClient));
    if (FAILED(hr) || !renderClient) {
        DLL_Log("[AVSyncProbe] Activate(render IAudioClient) failed: 0x%x", hr);
        shotCleanup();
        return false;
    }
    hr = renderClient->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, bufferDuration, 0, mixFormat, nullptr);
    if (FAILED(hr)) {
        DLL_Log("[AVSyncProbe] render Initialize failed: 0x%x", hr);
        shotCleanup();
        return false;
    }
    UINT32 renderBufferFrames = 0;
    if (FAILED(renderClient->GetBufferSize(&renderBufferFrames))) {
        shotCleanup();
        return false;
    }
    hr = renderClient->GetService(kIID_IAudioRenderClient, reinterpret_cast<void**>(&renderService));
    if (FAILED(hr) || !renderService) {
        DLL_Log("[AVSyncProbe] GetService(IAudioRenderClient) failed: 0x%x", hr);
        shotCleanup();
        return false;
    }
    hr = renderClient->GetService(kIID_IAudioClock, reinterpret_cast<void**>(&renderClock));
    if (FAILED(hr) || !renderClock) {
        DLL_Log("[AVSyncProbe] GetService(IAudioClock) failed: 0x%x", hr);
        shotCleanup();
        return false;
    }
    UINT64 clockFreq = 0;
    if (FAILED(renderClock->GetFrequency(&clockFreq)) || clockFreq == 0) {
        shotCleanup();
        return false;
    }
    // Diagnostic: the render stream's own reported latency (often 0 on HDMI/AVR, the whole reason
    // for this probe). Logged only for triage; not used in the measurement.
    REFERENCE_TIME renderStreamLatency100ns = 0;
    renderClient->GetStreamLatency(&renderStreamLatency100ns);

    hr = device->Activate(kIID_IAudioClient, CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&loopbackClient));
    if (FAILED(hr) || !loopbackClient) {
        DLL_Log("[AVSyncProbe] Activate(loopback IAudioClient) failed: 0x%x", hr);
        shotCleanup();
        return false;
    }
    hr = loopbackClient->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, bufferDuration, 0,
                                    mixFormat, nullptr);
    if (FAILED(hr)) {
        DLL_Log("[AVSyncProbe] loopback Initialize failed: 0x%x", hr);
        shotCleanup();
        return false;
    }
    hr = loopbackClient->GetService(kIID_IAudioCaptureClient, reinterpret_cast<void**>(&captureService));
    if (FAILED(hr) || !captureService) {
        DLL_Log("[AVSyncProbe] GetService(IAudioCaptureClient) failed: 0x%x", hr);
        shotCleanup();
        return false;
    }

    std::vector<float> markerMono;
    GenerateProbeMarkerMono(spec, markerMono);
    const UINT32 markerTotalFrames = static_cast<UINT32>(markerMono.size());
    if (markerTotalFrames == 0 || markerTotalFrames > renderBufferFrames) {
        shotCleanup();
        return false;
    }

    BYTE* renderBuf = nullptr;
    hr = renderService->GetBuffer(markerTotalFrames, &renderBuf);
    if (FAILED(hr) || !renderBuf) {
        DLL_Log("[AVSyncProbe] render GetBuffer failed: 0x%x", hr);
        shotCleanup();
        return false;
    }
    float* renderFloats = reinterpret_cast<float*>(renderBuf);
    for (UINT32 i = 0; i < markerTotalFrames; ++i) {
        const float s = markerMono[i];
        for (int c = 0; c < channels; ++c) {
            renderFloats[static_cast<size_t>(i) * channels + c] = s;
        }
    }
    renderService->ReleaseBuffer(markerTotalFrames, 0);

    // Start loopback first so the capture is already running when audio plays.
    if (FAILED(loopbackClient->Start())) {
        shotCleanup();
        return false;
    }
    loopbackStarted = true;
    // Capture the QPC at render Start (in 100-ns units, same basis as WASAPI qpcPosition). Anchoring
    // the measurement here captures the FULL render pipeline latency (startup/priming + engine +
    // endpoint -> loopback), which is what the audio actually contributes vs the video clock. The
    // IAudioClock-present anchor below only captures the engine-present -> loopback hop and
    // under-measures the render-domain delay.
    LARGE_INTEGER qpcFreqLI = {};
    LARGE_INTEGER startLI = {};
    QueryPerformanceFrequency(&qpcFreqLI);
    QueryPerformanceCounter(&startLI);
    const uint64_t renderStartQpc100ns =
        RawQpcToHundredNanoseconds(static_cast<uint64_t>(startLI.QuadPart), static_cast<uint64_t>(qpcFreqLI.QuadPart));
    if (FAILED(renderClient->Start())) {
        shotCleanup();
        return false;
    }
    renderStarted = true;

    // Capture loop: accumulate mono loopback samples and record (cumulativeFrame, qpc) per packet so
    // we can map the detected center frame to a QPC. Also sample the render clock to map render
    // stream frame 0 -> QPC. Bound the loop so a silent/failed endpoint cannot hang.
    std::vector<float> capturedMono;
    capturedMono.reserve(static_cast<size_t>(markerTotalFrames) * 2);
    std::vector<std::pair<size_t, uint64_t>> packetFrameQpc;  // (cumulativeMonoFrame, qpc100ns)
    uint64_t renderFrame0Qpc100ns = 0;
    bool haveRenderFrame0 = false;

    const double captureSeconds = static_cast<double>(spec.totalFrames()) / sampleRate + 0.5;  // margin
    const DWORD deadlineTick = GetTickCount() + static_cast<DWORD>(captureSeconds * 1000.0) + 500;
    const DWORD pollSleepMs = 5;
    // The full window stays the upper bound (it covers deep render paths); a shot normally ends as
    // soon as its marker burst and a quiet guard are captured (DetectCompletedMarkerCenterFrame).
    const size_t fullWindowFrames = static_cast<size_t>(markerTotalFrames) + static_cast<size_t>(sampleRate / 2);
    const char* stopReason = "deadline";

    while (GetTickCount() < deadlineTick) {
        if (!haveRenderFrame0) {
            UINT64 pos = 0, posQpc100ns = 0;
            if (SUCCEEDED(renderClock->GetPosition(&pos, &posQpc100ns)) && pos > 0 && posQpc100ns > 0) {
                const uint64_t framesPresented =
                    static_cast<uint64_t>((static_cast<double>(pos) / static_cast<double>(clockFreq)) * sampleRate);
                const uint64_t presented100ns = AudioFramesToHundredNanoseconds(framesPresented, sampleRate);
                if (posQpc100ns > presented100ns) {
                    renderFrame0Qpc100ns = posQpc100ns - presented100ns;
                    haveRenderFrame0 = true;
                }
            }
        }

        UINT32 packetFrames = 0;
        HRESULT pr = captureService->GetNextPacketSize(&packetFrames);
        if (FAILED(pr)) {
            stopReason = "capture_error";
            break;
        }
        if (packetFrames == 0) {
            Sleep(pollSleepMs);
            continue;
        }
        BYTE* data = nullptr;
        UINT32 framesAvail = 0;
        DWORD flags = 0;
        UINT64 devPos = 0, qpcPos = 0;
        pr = captureService->GetBuffer(&data, &framesAvail, &flags, &devPos, &qpcPos);
        if (FAILED(pr)) {
            stopReason = "capture_error";
            break;
        }
        const size_t baseFrame = capturedMono.size();
        if (qpcPos > 0) {
            packetFrameQpc.emplace_back(baseFrame, static_cast<uint64_t>(qpcPos));
        }
        if (data && framesAvail > 0 && (flags & AUDCLNT_BUFFERFLAGS_SILENT) == 0) {
            AppendMonoFromFloat(reinterpret_cast<const float*>(data), framesAvail, channels, capturedMono);
        } else if (framesAvail > 0) {
            capturedMono.insert(capturedMono.end(), framesAvail, 0.0f);
        }
        captureService->ReleaseBuffer(framesAvail);

        if (haveRenderFrame0 && DetectCompletedMarkerCenterFrame(capturedMono.data(), capturedMono.size(), spec) >= 0) {
            stopReason = "marker_complete";
            break;
        }
        if (haveRenderFrame0 && capturedMono.size() >= fullWindowFrames) {
            stopReason = "full_window";
            break;
        }
    }
    const double shotMs =
        static_cast<double>(NowQpc100ns() - shotStartQpc100ns) / static_cast<double>(kHundredNanosecondsPerMillisecond);

    if (!haveRenderFrame0 || packetFrameQpc.empty() || capturedMono.size() < static_cast<size_t>(spec.leadInFrames)) {
        DLL_Log(
            "[AVSyncProbe] shot: rejected reason=no_loopback_data stop=%s capFrames=%zu renderFrame0=%d shotMs=%.1f",
            stopReason, capturedMono.size(), haveRenderFrame0 ? 1 : 0, shotMs);
        shotCleanup();
        return false;
    }

    const int centerFrame =
        DetectMarkerCenterFrame(capturedMono.data(), capturedMono.size(), sampleRate, spec.markerFreqHz);
    if (centerFrame < 0) {
        DLL_Log("[AVSyncProbe] shot: rejected reason=marker_not_detected stop=%s capFrames=%zu shotMs=%.1f", stopReason,
                capturedMono.size(), shotMs);
        shotCleanup();
        return false;
    }

    // Map the detected marker-center frame -> loopback QPC via the packet whose base frame is the
    // largest <= centerFrame.
    size_t pktIdx = 0;
    for (size_t i = 0; i < packetFrameQpc.size(); ++i) {
        if (packetFrameQpc[i].first <= static_cast<size_t>(centerFrame)) {
            pktIdx = i;
        } else {
            break;
        }
    }
    const size_t pktBaseFrame = packetFrameQpc[pktIdx].first;
    const uint64_t pktBaseQpc = packetFrameQpc[pktIdx].second;
    const uint64_t centerOffset100ns =
        AudioFramesToHundredNanoseconds(static_cast<uint64_t>(centerFrame) - pktBaseFrame, sampleRate);
    const uint64_t loopbackCenterQpc100ns = pktBaseQpc + centerOffset100ns;

    // The marker CENTER is at stream frame leadInFrames + markerFrames/2 (aligning centers cancels
    // the Hann-window envelope on both sides).
    const uint64_t renderCenterFrame =
        static_cast<uint64_t>(spec.leadInFrames) + static_cast<uint64_t>(spec.markerFrames / 2);
    const uint64_t nominalCenterOffset100ns = AudioFramesToHundredNanoseconds(renderCenterFrame, sampleRate);

    // Start-anchored latency (APPLIED): render Start + nominal stream position of the marker center
    // to its actual loopback output = the full render pipeline latency the audio experiences vs the
    // video content clock (startup/priming + engine + endpoint -> loopback tap).
    const uint64_t startCenterQpc100ns = renderStartQpc100ns + nominalCenterOffset100ns;
    const double latencyStartMs = ComputeRenderLatencyMs(loopbackCenterQpc100ns, startCenterQpc100ns);

    // IAudioClock-present-anchored latency (DIAGNOSTIC ONLY): engine-present -> loopback hop only.
    // An earlier revision applied this; it under-measures the render-domain delay by the priming term.
    const uint64_t renderCenterQpc100ns =
        renderFrame0Qpc100ns + AudioFramesToHundredNanoseconds(renderCenterFrame, sampleRate);
    const double latencyPresentMs = ComputeRenderLatencyMs(loopbackCenterQpc100ns, renderCenterQpc100ns);

    DLL_Log(
        "[AVSyncProbe] shot: centerFrame=%d (capFrames=%zu) loopbackCenterQpc=%llu startAnchor=%.3f ms "
        "presentAnchor=%.3f ms renderStartQpc=%llu renderFrame0Qpc=%llu renderStreamLatency=%lldus stop=%s "
        "shotMs=%.1f",
        centerFrame, capturedMono.size(), static_cast<unsigned long long>(loopbackCenterQpc100ns), latencyStartMs,
        latencyPresentMs, static_cast<unsigned long long>(renderStartQpc100ns),
        static_cast<unsigned long long>(renderFrame0Qpc100ns), static_cast<long long>(renderStreamLatency100ns / 10),
        stopReason, shotMs);

    if (!IsPlausibleLatencyMs(latencyStartMs)) {
        shotCleanup();
        return false;  // outlier shot discarded; the median gate handles the rest
    }

    if (outMs) {
        *outMs = latencyStartMs;
    }
    shotCleanup();
    return true;
}

}  // namespace

RenderLatencyProbeResult MeasureRenderEndpointLatency(const std::string& selector,
                                                      ce::av_sync::LatencyChannelBlock* sessionChannel,
                                                      const std::atomic<bool>* cancel) {
    RenderLatencyProbeResult result;

    HRESULT hrInit = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool coInitOwned = SUCCEEDED(hrInit);
    if (hrInit == RPC_E_CHANGED_MODE) {
        // Already initialized in a different model on this thread; fine, just must not uninitialize.
        hrInit = S_OK;
    } else if (FAILED(hrInit)) {
        DLL_Log("[AVSyncProbe] CoInitializeEx failed: 0x%x", hrInit);
        return result;
    }

    IMMDeviceEnumerator* enumerator = nullptr;
    IMMDevice* device = nullptr;
    IAudioClient* probeClient = nullptr;  // transient, only for GetMixFormat
    WAVEFORMATEX* mixFormat = nullptr;

    auto cleanup = [&]() {
        SafeRelease(probeClient);
        SafeRelease(device);
        SafeRelease(enumerator);
        if (mixFormat) {
            CoTaskMemFree(mixFormat);
            mixFormat = nullptr;
        }
        if (coInitOwned) {
            CoUninitialize();
        }
    };

    HRESULT hr = CoCreateInstance(kCLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL, kIID_IMMDeviceEnumerator,
                                  reinterpret_cast<void**>(&enumerator));
    if (FAILED(hr) || !enumerator) {
        DLL_Log("[AVSyncProbe] CoCreateInstance(MMDeviceEnumerator) failed: 0x%x", hr);
        cleanup();
        return result;
    }

    device = FindEndpoint(enumerator, selector, eRender);
    if (!device) {
        DLL_Log("[AVSyncProbe] no output to measure for '%s'", selector.empty() ? "default" : selector.c_str());
        cleanup();
        return result;
    }

    result.deviceKey = EndpointId(device);

    hr = device->Activate(kIID_IAudioClient, CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&probeClient));
    if (FAILED(hr) || !probeClient) {
        DLL_Log("[AVSyncProbe] Activate(render IAudioClient) failed: 0x%x", hr);
        cleanup();
        return result;
    }
    hr = probeClient->GetMixFormat(&mixFormat);
    if (FAILED(hr) || !mixFormat) {
        DLL_Log("[AVSyncProbe] GetMixFormat failed: 0x%x", hr);
        cleanup();
        return result;
    }

    const int sampleRate = static_cast<int>(mixFormat->nSamplesPerSec);
    const int channels = static_cast<int>(mixFormat->nChannels);
    const int bitsPerSample = static_cast<int>(mixFormat->wBitsPerSample);
    const int blockAlign = static_cast<int>(mixFormat->nBlockAlign);
    const uint32_t channelMask = ExtractChannelMask(mixFormat);
    REFERENCE_TIME defaultPeriod = 0;
    REFERENCE_TIME minPeriod = 0;
    const bool havePeriods = SUCCEEDED(probeClient->GetDevicePeriod(&defaultPeriod, &minPeriod));
    const uint64_t defaultPeriod100ns =
        havePeriods ? static_cast<uint64_t>(std::max<REFERENCE_TIME>(0, defaultPeriod)) : 0;
    const uint64_t minPeriod100ns = havePeriods ? static_cast<uint64_t>(std::max<REFERENCE_TIME>(0, minPeriod)) : 0;
    result.sampleRate = sampleRate;
    result.channels = channels;
    const std::string deviceKey =
        MakeRenderEndpointCacheKey(result.deviceKey, sampleRate, channels, bitsPerSample, blockAlign, channelMask,
                                   defaultPeriod100ns, minPeriod100ns);
    result.deviceKey = deviceKey;

    const bool sessionChannelAttached = sessionChannel != nullptr;
    DLL_Log(
        "[AVSyncProbe] endpoint: key=%s rate=%d channels=%d bits=%d blockAlign=%d channelMask=0x%x "
        "devicePeriod=%lluus minPeriod=%lluus cacheMode=%s",
        deviceKey.c_str(), sampleRate, channels, bitsPerSample, blockAlign, channelMask,
        static_cast<unsigned long long>(defaultPeriod100ns / 10), static_cast<unsigned long long>(minPeriod100ns / 10),
        sessionChannelAttached ? "memory+session" : "memory");

    // Cache lookup: this process's memory first, then the controller-owned session channel. No persistent endpoint
    // latency file is used.
    double cached = 0.0;
    const char* source = LookupCache(deviceKey, &cached, sessionChannel);
    if (source && IsPlausibleLatencyMs(cached)) {
        DLL_Log("[AVSyncProbe] cache=%s_hit key=%s latency=%.3f ms entries=%zu (no marker rendered)", source,
                deviceKey.c_str(), cached, MemoryCacheEntryCount());
        result.ok = true;
        result.fromCache = true;
        result.latencyMs = cached;
        cleanup();
        return result;
    }
    DLL_Log("[AVSyncProbe] cache=miss key=%s entries=%zu sessionChannel=%d", deviceKey.c_str(), MemoryCacheEntryCount(),
            sessionChannelAttached ? 1 : 0);

    if (!IsIEEEFloatFormat(mixFormat)) {
        DLL_Log("[AVSyncProbe] fallback reason=unsupported_mix_format tag=%u bits=%u",
                static_cast<unsigned>(mixFormat->wFormatTag), static_cast<unsigned>(mixFormat->wBitsPerSample));
        cleanup();
        return result;
    }

    const ProbeMarkerSpec spec = ResolveProbeMarkerSpec(sampleRate);
    if (!spec.valid) {
        DLL_Log("[AVSyncProbe] fallback reason=marker_likely_audible rate=%d minSafeRate=44100", sampleRate);
        cleanup();
        return result;
    }

    // probeClient was only needed for GetMixFormat; per-shot clients are activated fresh.
    SafeRelease(probeClient);

    DLL_Log(
        "[AVSyncProbe] probing: key=%s markerFreq=%.0fHz amplitude=%.5f frames(lead=%d marker=%d tail=%d) "
        "shots=%d audibility=near_inaudible",
        deviceKey.c_str(), spec.markerFreqHz, spec.amplitude, spec.leadInFrames, spec.markerFrames, spec.tailFrames,
        kProbeShots);

    const uint64_t probeStartQpc100ns = NowQpc100ns();
    std::vector<double> shots;
    shots.reserve(kProbeShots);
    for (int i = 0; i < kProbeShots && !(cancel && cancel->load(std::memory_order_acquire)); ++i) {
        double ms = 0.0;
        if (MeasureOnceMs(device, mixFormat, spec, sampleRate, channels, &ms)) {
            shots.push_back(ms);
        }
    }

    const MedianLatencyResult agg = MedianWithConsistency(shots, kProbeMinAgreeingShots, kProbeMaxSpreadMs);
    const double probeMs = static_cast<double>(NowQpc100ns() - probeStartQpc100ns) /
                           static_cast<double>(kHundredNanosecondsPerMillisecond);
    if (!agg.ok) {
        double minShot = 0.0;
        double maxShot = 0.0;
        if (!shots.empty()) {
            const auto mm = std::minmax_element(shots.begin(), shots.end());
            minShot = *mm.first;
            maxShot = *mm.second;
        }
        DLL_Log(
            "[AVSyncProbe] fallback reason=no_consensus measuredShots=%zu/%d need=%d maxSpread=%.1fms "
            "observedSpread=%.3fms confidence=low probeMs=%.1f",
            shots.size(), kProbeShots, kProbeMinAgreeingShots, kProbeMaxSpreadMs,
            shots.empty() ? 0.0 : maxShot - minShot, probeMs);
        cleanup();
        return result;
    }

    result.ok = true;
    result.measured = true;
    result.latencyMs = agg.latencyMs;

    StoreMemoryCache(deviceKey, agg.latencyMs, sessionChannel);
    DLL_Log(
        "[AVSyncProbe] measured: agreeingShots=%d/%d key=%s latency=%.3f ms cache=%s entries=%zu "
        "confidence=high probeMs=%.1f",
        agg.agreeingCount, kProbeShots, deviceKey.c_str(), agg.latencyMs,
        sessionChannelAttached ? "memory+session" : "memory", MemoryCacheEntryCount(), probeMs);

    cleanup();
    return result;
}

namespace {

// At the same time, so a recording waits for the slowest endpoint and not for all of them.
std::vector<double> MeasureAtOnce(const std::vector<std::string>& endpoints,
                                  ce::av_sync::LatencyChannelBlock* sessionChannel) {
    std::vector<double> latencies(endpoints.size(), -1.0);
    const auto measure = [&](size_t index) {
        const RenderLatencyProbeResult result = MeasureRenderEndpointLatency(endpoints[index], sessionChannel);
        if (result.ok)
            latencies[index] = result.latencyMs;
    };
    std::vector<std::thread> others;
    for (size_t index = 1; index < endpoints.size(); ++index) {
        try {
            others.emplace_back(WithInheritedLogRoute([&measure, index] { measure(index); }));
        } catch (const std::exception& error) {
            DLL_Log("[AVSyncProbe] measuring in turn, no thread available: %s", error.what());
            measure(index);
        }
    }
    if (!endpoints.empty())
        measure(0);
    for (std::thread& other : others)
        other.join();
    return latencies;
}

}  // namespace

std::vector<double> MeasureRenderEndpointLatencies(const std::vector<std::string>& selectors,
                                                   ce::av_sync::LatencyChannelBlock* sessionChannel) {
    return MeasureEachEndpointOnce(ResolveOutputs(selectors), [&](const std::vector<std::string>& endpoints) {
        return MeasureAtOnce(endpoints, sessionChannel);
    });
}

ce::av_sync::LatencyChannelBlock* AcceptRenderLatencyChannel(void* channelBlock) {
    auto* block = static_cast<ce::av_sync::LatencyChannelBlock*>(channelBlock);
    if (block && !ce::av_sync::IsLatencyChannelCompatible(*block)) {
        DLL_Log("[AVSyncProbe] sessionChannel=rejected (incompatible block); this process will probe");
        block = nullptr;
    }
    DLL_Log("[AVSyncProbe] sessionChannel=%s", block ? "attached" : "detached");
    return block;
}

}  // namespace ce::audio
