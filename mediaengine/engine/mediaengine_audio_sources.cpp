#include "mediaengine_internal.h"

#include "mediaengine/audio/audio_route_plan.h"
#include "mediaengine/audio/track_titles.h"

namespace {

int64_t CaptureDelay100ns(const AudioConfig& source) {
    return std::llround(static_cast<double>(source.captureLatencyMs) * 10'000.0);
}

}  // namespace

// Turns the configured audio sources into the engine's routes: one AudioSource per (source, track), one encoder per
// track, one physical capture per endpoint or program.

std::map<int, AudioEncoder*> MediaEngine::BuildAudioSources(const AppConfig& appConfig, const PacketSink& onPacket) {
    audioSources.clear();
    std::map<int, AudioEncoder*> trackToEncoder;
    const ce::audio::AudioRoutePlan plan = ce::audio::PlanAudioRoutes(appConfig.audioSources);
    for (const auto& dropped : plan.duplicates) {
        const AudioConfig& source = appConfig.audioSources[dropped.source];
        DLL_Log(
            "[AudioRoute] WARNING: configured source %zu (%s '%s') is already recorded on track %d; skipped there, a "
            "second copy would only make it louder and hollow",
            dropped.source, source.sourceType == AudioConfig::AppAudio ? "program" : "device",
            source.sourceType == AudioConfig::AppAudio ? source.processName.c_str()
                                                       : (source.device.empty() ? "default" : source.device.c_str()),
            dropped.track);
    }

    const std::map<int, std::string> titles =
        ce::audio::TrackTitles(plan, appConfig.audioSources, [this](const AudioConfig& source) {
            return instance.audioBackend->EndpointName(source.device, source.sourceType == AudioConfig::SystemAudio);
        });

    for (const auto& route : plan.routes) {
        const AudioConfig& configured = appConfig.audioSources[route.source];
        const TrackAudioFormat trackFormat = GetTrackAudioFormat(route.track);
        AudioSource source;
        source.config = configured;
        source.config.outputChannels = configured.downmix ? 2 : trackFormat.channels;
        source.config.outputChannelMask =
            configured.downmix ? DefaultChannelMaskForChannels(2) : trackFormat.channelMask;
        source.config.trackTitle = titles.at(route.track);

        // The first source of a track owns its encoder; the others of that track mix into it.
        const auto known = trackToEncoder.find(route.track);
        if (known == trackToEncoder.end()) {
            auto encoder = std::make_unique<AudioEncoder>();
            if (!encoder->Init(source.config, onPacket)) {
                DLL_Log("[AudioRoute] ERROR: audio encoder for track %d failed (codec=%s)", route.track,
                        configured.codec.c_str());
                continue;
            }
            encoder->SetVideoTimeGetter([this]() { return GetVideoElapsedMs(); });
            if (videoEnc)
                videoEnc->AddAudioContext(source.config, encoder->GetCodecContext(), route.track);
            trackToEncoder[route.track] = encoder.get();
            source.encoder = std::move(encoder);
        }
        source.sharedEncoderPtr = trackToEncoder[route.track];
        source.track = route.track;
        source.configuredSourceIndex = route.source;
        source.sourceType = configured.sourceType;
        source.mixChannels = source.config.outputChannels > 0 ? source.config.outputChannels : 2;
        source.mixChannelMask = source.config.outputChannelMask != 0
                                    ? source.config.outputChannelMask
                                    : DefaultChannelMaskForChannels(source.mixChannels);
        if (configured.sourceType == AudioConfig::AppAudio) {
            ce::audio::AlignedProgramCapture::Surroundings surroundings;
            surroundings.outputs = outputWatch.Heard();
            surroundings.findOutput = [this, name = configured.processName, processId = configured.processId] {
                outputWatch.Find(name, processId);
            };
            if (configured.captureLatencyMeasured)
                surroundings.outputDelay = CaptureDelay100ns(configured);
            surroundings.runAside = instance.runAudioAside;
            source.appCapture = std::make_unique<ce::audio::AlignedProgramCapture>(
                [this] { return instance.audioBackend->CreateProgramCapture(instance.roleHostPath); },
                std::move(surroundings));
            source.appCapture->SetRequestedFormat(48000, source.mixChannels, source.mixChannelMask);
        } else {
            source.capture = instance.audioBackend->CreateEndpointCapture();
        }
        InitAudioSourceBuffers(source, route.source);
        DLL_Log("[AudioRoute] Route %zu: configured source %zu (type=%d device=%s process=%s codec=%s) -> track %d (%s)",
                audioSources.size(), route.source, static_cast<int>(configured.sourceType),
                configured.device.empty() ? "default" : configured.device.c_str(),
                configured.processName.empty() ? "N/A" : configured.processName.c_str(), configured.codec.c_str(),
                route.track, source.encoder ? "new encoder" : "shares the track's encoder");
        audioSources.push_back(std::move(source));
    }
    CoalesceCaptureRoutes();
    return trackToEncoder;
}

void MediaEngine::CoalesceCaptureRoutes() {
    std::map<std::string, size_t> owners;
    std::map<std::string, std::pair<int, uint32_t>> appCaptureFormats;
    size_t sharedRouteCount = 0;

    for (const auto& src : audioSources) {
        if (src.sourceType != AudioConfig::AppAudio)
            continue;
        auto& format = appCaptureFormats[ce::audio::CaptureIdentity(src.config)];
        if (src.mixChannels > format.first)
            format = {src.mixChannels, src.mixChannelMask};
    }

    for (size_t idx = 0; idx < audioSources.size(); ++idx) {
        auto& src = audioSources[idx];
        const std::string identity = ce::audio::CaptureIdentity(src.config);
        const auto [owner, inserted] = owners.emplace(identity, idx);
        src.captureFanoutOwnerIndex = owner->second;
        if (inserted) {
            if (src.appCapture) {
                const auto format = appCaptureFormats[identity];
                src.appCapture->SetRequestedFormat(48000, format.first, format.second);
                DLL_Log("[AudioRoute] App capture owner=%zu configuredSource=%zu requests shared format=%dch/0x%x", idx,
                        src.configuredSourceIndex, format.first, format.second);
            }
            continue;
        }
        src.capture.reset();
        src.appCapture.reset();
        ++sharedRouteCount;
        DLL_Log(
            "[AudioRoute] Source route src=%zu track=%d shares physical capture owner=%zu track=%d configuredSource=%zu "
            "type=%d format=%dch/0x%x",
            idx, src.track, owner->second, audioSources[owner->second].track, src.configuredSourceIndex,
            static_cast<int>(src.sourceType), src.mixChannels, src.mixChannelMask);
    }

    DLL_Log("[AudioRoute] Capture topology: physical=%zu routedFollowers=%zu totalRoutes=%zu", owners.size(),
            sharedRouteCount, audioSources.size());
}

// Starts every capture and returns how many run.
int MediaEngine::StartAudioCaptures() {
    int started = 0;
    std::vector<std::string> played;    // the outputs the programs play on
    std::vector<std::string> recorded;  // the outputs that are recorded anyway
    bool measured = false;              // a source's delay depends on the output it hears
    for (AudioSource& src : audioSources) {
        src.outputCorrection.Reset();
        src.heardEndpoint = src.sourceType == AudioConfig::Microphone
                                ? 0
                                : instance.audioBackend->EndpointKey(src.config.device, true);
        if (src.appCapture)
            played.push_back(src.config.device);
        else if (src.capture && src.sourceType == AudioConfig::SystemAudio)
            recorded.push_back(src.config.device);
        measured = measured || src.config.captureLatencyMeasured;
    }
    outputWatch.Start(recorded, played, audioSources.size(), measured);
    audioCapturesFailedThisRecording = 0;
    for (size_t srcIdx = 0; srcIdx < audioSources.size(); ++srcIdx) {
        if (StartAudioCapture(srcIdx))
            ++started;
        else if (audioSources[srcIdx].captureFanoutOwnerIndex == srcIdx)
            ++audioCapturesFailedThisRecording;
    }
    return started;
}

void MediaEngine::ObserveOutputs() {
    if (!audioStopDrainRequested.load(std::memory_order_acquire))
        outputWatch.Heard()->SetRecordingStart(recordingStartSystemQpc100ns.load(std::memory_order_acquire));
    outputWatch.Collect();
}

// Reads the next packet of the capture a route owns. What an output played also times the programs on it. An output that
// is another one than when the recording began delivers earlier or later than the recording makes up for; its sound is
// placed accordingly.
bool MediaEngine::ReadCapture(size_t srcIdx, AudioPacket& packet) {
    AudioSource& src = audioSources[srcIdx];
    if (src.appCapture)
        return src.appCapture->GetNextPacket(packet);
    if (!src.capture || !src.capture->GetNextPacket(packet))
        return false;
    if (src.sourceType != AudioConfig::SystemAudio)
        return true;
    const int64_t given = CaptureDelay100ns(src.config);
    const bool measured = src.config.captureLatencyMeasured;
    const std::optional<int64_t> delay =
        outputWatch.Observe(srcIdx, packet, measured ? std::nullopt : std::optional<int64_t>(given));
    if (measured && ce::audio::IsAudio(packet))
        src.outputCorrection.Apply(packet, delay.value_or(given) - given, outputWatch.Heard()->RecordingStart());
    return true;
}

// Starts the capture a route owns; the route's followers are fed from it.
bool MediaEngine::StartAudioCapture(size_t srcIdx) {
    AudioSource& src = audioSources[srcIdx];
    if (src.captureFanoutOwnerIndex != srcIdx) {
        DLL_Log("[AudioRoute] Route src=%zu track=%d uses capture owner=%zu", srcIdx, src.track,
                src.captureFanoutOwnerIndex);
        return false;
    }
    bool started = false;
    if (src.appCapture) {
        if (!src.config.processName.empty())
            started = src.appCapture->StartByName(src.config.processName, src.config.processExclusions);
        else if (src.config.processId != 0)
            started = src.appCapture->StartByPID(src.config.processId);
    } else if (src.capture) {
        started = src.capture->Start(src.config.device, src.sourceType == AudioConfig::SystemAudio);
    }
    DLL_Log("[AudioRoute] Capture of src=%zu track=%d type=%d (%s) %s", srcIdx, src.track,
            static_cast<int>(src.sourceType),
            src.appCapture ? src.config.processName.c_str()
                           : (src.config.device.empty() ? "default" : src.config.device.c_str()),
            started ? "started" : "FAILED to start");
    return started;
}

ce::audio::ProgramCapture* MediaEngine::GetAppCaptureForRoute(size_t srcIdx) {


        if (srcIdx >= audioSources.size()) {
            return nullptr;
        }
        const size_t ownerIdx = audioSources[srcIdx].captureFanoutOwnerIndex;
        if (ownerIdx >= audioSources.size()) {
            return nullptr;
        }
        return audioSources[ownerIdx].appCapture.get();

}


void MediaEngine::InitAudioSourceBuffers(AudioSource& source, size_t sourceIdx) {


        constexpr int kMixerSampleRate = 48000;
        // Under heavy overload the picture can fall tens of seconds behind real time while the file's own lengths stay
        // exact. The sound waits here for it; only what exceeds this is lost.
        constexpr size_t ringBufferSeconds = 30;
        const int channels = std::clamp(source.mixChannels, 1, 8);
        const size_t capacity = static_cast<size_t>(kMixerSampleRate) * ringBufferSeconds * channels;
        source.fullRingBufferCapacityFloats = capacity;

        // App-audio sources commonly target candidate processes that may not be
        // running (a "capture whichever game is running" profile). Allocating the
        // full multi-second CFR retention buffer (~11.5 MB at 30s/48k/stereo) for
        // every such source wastes memory on sources that never capture. Start app
        // sources with a small buffer and grow in-place to full capacity on first
        // captured audio (see AudioLoop). System/mic sources are always active, so
        // they keep full capacity immediately.
        constexpr size_t kAppAudioInitialRingBufferSeconds = 1;
        const size_t initialCapacity = (source.appCapture != nullptr)
                                           ? std::min(capacity, static_cast<size_t>(kMixerSampleRate) *
                                                                    kAppAudioInitialRingBufferSeconds * channels)
                                           : capacity;
        source.ringBuffer = std::make_unique<AudioRingBuffer>(initialCapacity);
        DLL_Log(
            "MediaEngine::Init RingBuffer created for source %zu. Cap=%zu floats (initial, full=%zu floats/%zus), "
            "rate=%d channels=%d mask=0x%x deferred=%d",
            sourceIdx, initialCapacity, capacity, ringBufferSeconds, kMixerSampleRate, channels, source.mixChannelMask,
            initialCapacity < capacity ? 1 : 0);

        source.syncResampler = std::make_unique<AudioResampler>();
        AudioResampler::InputFormat syncInFmt;
        syncInFmt.sampleRate = kMixerSampleRate;
        syncInFmt.channels = channels;
        syncInFmt.bitsPerSample = 32;
        syncInFmt.validBitsPerSample = 32;
        syncInFmt.isFloat = true;
        syncInFmt.blockAlign = channels * 4;
        syncInFmt.channelMask = source.mixChannelMask;
        AudioResampler::OutputFormat syncOutFmt;
        syncOutFmt.sampleRate = kMixerSampleRate;
        syncOutFmt.channels = channels;
        syncOutFmt.sampleFmt = AV_SAMPLE_FMT_FLT;
        syncOutFmt.channelMask = source.mixChannelMask;
        source.syncResampler->Init(syncInFmt, syncOutFmt);
        DLL_Log("MediaEngine::Init SyncResampler created for source %zu (rate=%d channels=%d)", sourceIdx,
                kMixerSampleRate, channels);

}
