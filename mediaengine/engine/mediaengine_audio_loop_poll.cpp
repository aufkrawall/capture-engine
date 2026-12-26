#include "mediaengine_audio_state.h"

#include "mediaengine/audio/audio_fault_accounting.h"

namespace {

constexpr int kEpochJoinFadeSamples = 48000 / 750;  // 1.3 ms, as at every other seam

// Whether a source's first packet can be dropped because all of it was played before the recording began.
bool EndsBeforeStart(const AudioPacket& packet, int64_t startQpc100ns) {
    if (packet.data.empty() || packet.blockAlign <= 0)
        return false;
    return ce::audio::EndsBeforeRecordingStart(packet.qpcPosition,
                                               packet.data.size() / static_cast<size_t>(packet.blockAlign),
                                               packet.sampleRate, startQpc100ns);
}

}  // namespace

bool MediaEngine::AudioLoopPollSource(AudioLoopState& s, size_t srcIdx) {
    auto& sourceTimestamps = s.sourceTimestamps;
    auto& sourceLoggedPreStartDrop = s.sourceLoggedPreStartDrop;
    auto& sourceLastPackets = s.sourceLastPackets;
    auto& sourceCaptureEpochs = s.sourceCaptureEpochs;
    auto& captureFanoutPacketCounts = s.captureFanoutPacketCounts;
    auto& batchedPreStartDiscardCounts = s.batchedPreStartDiscardCounts;
    auto& pendingEpochPackets = s.pendingEpochPackets;
    auto& captureFanoutQueues = s.captureFanoutQueues;
    auto& gotAnyPacket = s.gotAnyPacket;

    auto& src = audioSources[srcIdx];
    auto& packet = s.packet;
        bool gotPacket = false;

        const uint64_t requestedEpochReset = src.epochResetRequested->load(std::memory_order_acquire);
        const uint64_t acknowledgedEpochReset = src.epochResetAcknowledged->load(std::memory_order_acquire);
        if (requestedEpochReset != 0 && requestedEpochReset != acknowledgedEpochReset) {
            // The pull owner is still encoding the previous epoch's ring/sync/post tail.
            // Do not poll new capture data into route state until it acknowledges the reset.
            if (!s.stopDrain)
                return false;
            CompleteEpochResetForStop(src, srcIdx);
        }

        if (!pendingEpochPackets[srcIdx].empty()) {
            packet = std::move(pendingEpochPackets[srcIdx].front());
            pendingEpochPackets[srcIdx].pop_front();
            gotPacket = true;
            DLL_Log(
                "[AudioEpoch] Consuming deferred epoch record after pull acknowledgement src=%zu track=%d "
                "epoch=%llu remaining=%zu",
                srcIdx, src.track, static_cast<unsigned long long>(packet.captureEpoch),
                pendingEpochPackets[srcIdx].size());
        } else {
            bool packetCameFromPhysicalCapture = false;
            if (!captureFanoutQueues[srcIdx].empty()) {
                packet = std::move(captureFanoutQueues[srcIdx].front());
                captureFanoutQueues[srcIdx].pop_front();
                gotPacket = true;
            } else {
                // Poll the one physical capture that owns this route group.
                if (src.appCapture) {
                    gotPacket = ReadCapture(srcIdx, packet);
                    if (!gotPacket && src.appCapture->HasIntegrityFailure() &&
                        !processLoopbackIntegrityFailureSignaled) {
                        processLoopbackIntegrityFailureSignaled = true;
                        const uint32_t status = src.appCapture->GetTransportStatus();
                        DLL_Log(
                            "[AudioLoop] FATAL: app-audio transport integrity failure src=%zu track=%d "
                            "status=%u; requesting a failed recording stop",
                            srcIdx, src.track, status);
                        if (auto publication = sharedMemLayout.Publish(); publication) {
                            publication->runtimeState.recordingFailureCode.store(
                                static_cast<uint32_t>(RecordingFailureCode::ProcessLoopbackTransportIntegrity),
                                std::memory_order_release);
                            publication->runtimeState.cmdStopRecording.store(true,
                                                                                 std::memory_order_release);
                        }
                    }
                } else if (src.capture) {
                    gotPacket = ReadCapture(srcIdx, packet);
                }
                packetCameFromPhysicalCapture = gotPacket;
            }

            // During WGC startup, process-loopback queues can contain over a
            // second of packets preceding the shared video anchor. Removing
            // only one stale packet per outer pass lets live audio remain
            // hundreds of milliseconds behind. Drain a bounded batch before
            // doing any resampling, while preserving evidence needed by the
            // startup-rebase policy.
            constexpr size_t kMaxPreStartDiscardBatchPackets = 512;
            size_t batchedDiscards = 0;
            const int64_t startQpc100ns = recordingStartSystemQpc100ns.load(std::memory_order_acquire);
            while (packetCameFromPhysicalCapture && gotPacket && sourceTimestamps[srcIdx] == 0 &&
                   EndsBeforeStart(packet, startQpc100ns) && batchedDiscards < kMaxPreStartDiscardBatchPackets) {
                // A program that already plays is waited for at the start.
                for (size_t routeIdx = 0; routeIdx < audioSources.size(); ++routeIdx) {
                    if (audioSources[routeIdx].captureFanoutOwnerIndex == srcIdx &&
                        src.sourceType == AudioConfig::AppAudio) {
                        audioSources[routeIdx].sawSyncPendingPackets = true;
                    }
                }
                ++batchedDiscards;
                gotAnyPacket = true;
                packet = {};
                gotPacket = ReadCapture(srcIdx, packet);
            }
            if (batchedDiscards > 0) {
                batchedPreStartDiscardCounts[srcIdx] += batchedDiscards;
                if (!sourceLoggedPreStartDrop[srcIdx] || batchedDiscards == kMaxPreStartDiscardBatchPackets) {
                    DLL_Log(
                        "[AudioLoop] Batched pre-start discard owner=%zu packets=%zu total=%llu "
                        "start=%lld nextPacket=%lld fanoutRoutes=%zu%s",
                        srcIdx, batchedDiscards,
                        static_cast<unsigned long long>(batchedPreStartDiscardCounts[srcIdx]),
                        static_cast<long long>(startQpc100ns / 10000),
                        static_cast<long long>(gotPacket ? packet.timestamp : 0),
                        static_cast<size_t>(std::count_if(audioSources.begin(), audioSources.end(),
                                                          [srcIdx](const AudioSource& route) {
                                                              return route.captureFanoutOwnerIndex == srcIdx;
                                                          })),
                        batchedDiscards == kMaxPreStartDiscardBatchPackets ? " batch_limit" : "");
                    sourceLoggedPreStartDrop[srcIdx] = true;
                }
            }

            const bool packetStillPreStart =
                gotPacket && sourceTimestamps[srcIdx] == 0 && EndsBeforeStart(packet, startQpc100ns);
            if (packetCameFromPhysicalCapture && gotPacket && !packetStillPreStart &&
                src.captureFanoutOwnerIndex == srcIdx) {
                size_t followerCount = 0;
                for (size_t routeIdx = srcIdx + 1; routeIdx < audioSources.size(); ++routeIdx) {
                    if (audioSources[routeIdx].captureFanoutOwnerIndex != srcIdx) {
                        continue;  // not a follower of this owner; keep scanning
                    }
                    captureFanoutQueues[routeIdx].push_back(packet);
                    ++followerCount;
                }
                if (followerCount > 0) {
                    ++captureFanoutPacketCounts[srcIdx];
                    if (captureFanoutPacketCounts[srcIdx] == 1 ||
                        captureFanoutPacketCounts[srcIdx] % 1000 == 0) {
                        DLL_Log(
                            "[AudioRoute] Fanned packet owner=%zu routes=%zu packet=%llu "
                            "pendingFollowerMax=%zu qpc=%llu",
                            srcIdx, followerCount + 1,
                            static_cast<unsigned long long>(captureFanoutPacketCounts[srcIdx]),
                            [&]() {
                                size_t maximum = 0;
                                for (size_t routeIdx = 0; routeIdx < captureFanoutQueues.size(); ++routeIdx) {
                                    if (audioSources[routeIdx].captureFanoutOwnerIndex == srcIdx) {
                                        maximum = std::max(maximum, captureFanoutQueues[routeIdx].size());
                                    }
                                }
                                return maximum;
                            }(),
                            static_cast<unsigned long long>(packet.qpcPosition));
                    }
                }
            }
        }

        // Another device than before: nothing is known about its clock, and the programs on it are heard here from now on.
        const uint64_t endpoint = packet.endpointKey != 0 ? packet.endpointKey : packet.playedOn;
        if (gotPacket && endpoint != 0 && endpoint != src.heardEndpoint) {
            if (packet.endpointKey != 0)
                ce::audio::NotePlacementDriftDeviceChange(src.placementDrift);
            src.heardEndpoint = endpoint;
        }

        if (gotPacket && packet.recordType == AudioPacketRecordType::EpochStart) {
            src.sawCaptureEpoch = true;
            const uint64_t previousCaptureEpoch = sourceCaptureEpochs[srcIdx];
            if (packet.captureEpoch != 0 && previousCaptureEpoch == 0) {
                sourceCaptureEpochs[srcIdx] = packet.captureEpoch;
            }
            if (ce::audio::IsAudioCaptureEpochTransition(previousCaptureEpoch, packet.captureEpoch)) {
                if (!FlushCaptureResamplerForEpoch(src, srcIdx, previousCaptureEpoch, packet.captureEpoch)) {
                    pendingEpochPackets[srcIdx].push_front(std::move(packet));
                    return false;
                }
                src.epochResetRequested->store(packet.captureEpoch, std::memory_order_release);
                audioDrainSignal.Notify();
                gotAnyPacket = true;
                DLL_Log(
                    "[AudioEpoch] Ordered epoch start requested pull reset src=%zu track=%d type=%d "
                    "epoch=%llu->%llu ringBuffered=%zu",
                    srcIdx, src.track, static_cast<int>(src.sourceType),
                    static_cast<unsigned long long>(previousCaptureEpoch),
                    static_cast<unsigned long long>(packet.captureEpoch),
                    src.ringBuffer ? src.ringBuffer->GetAvailable() /
                                         static_cast<size_t>(std::clamp(src.mixChannels, 1, 8))
                                   : 0);
                return false;
            }
            gotAnyPacket = true;
            DLL_Log(
                "[AudioRoute] Ordered epoch start reached src=%zu track=%d type=%d epoch=%llu previous=%llu "
                "ringBuffered=%zu",
                srcIdx, src.track, static_cast<int>(src.sourceType),
                static_cast<unsigned long long>(packet.captureEpoch),
                static_cast<unsigned long long>(previousCaptureEpoch),
                src.ringBuffer
                    ? src.ringBuffer->GetAvailable() / static_cast<size_t>(std::clamp(src.mixChannels, 1, 8))
                    : 0);
            return false;
        }

        if (gotPacket && (packet.recordType == AudioPacketRecordType::EndOfStream || packet.endOfStream)) {
            if (src.appCaptureRouteEnded) {
                src.appCaptureRouteEnded->store(true, std::memory_order_release);
            }
            src.timelineValid = true;
            gotAnyPacket = true;
            DLL_Log(
                "[AudioRoute] Ordered app capture end reached src=%zu track=%d process=%s epoch=%llu "
                "buffered=%zu; future source gaps are timeline silence until a new epoch live-joins",
                srcIdx, src.track, src.config.processName.empty() ? "<none>" : src.config.processName.c_str(),
                static_cast<unsigned long long>(packet.captureEpoch),
                src.ringBuffer
                    ? src.ringBuffer->GetAvailable() / static_cast<size_t>(std::clamp(src.mixChannels, 1, 8))
                    : 0);
            return false;
        }

        if (gotPacket && !packet.data.empty()) {
            const bool resumedAfterEnd =
                src.appCaptureRouteEnded && src.appCaptureRouteEnded->load(std::memory_order_acquire);
            const uint64_t previousCaptureEpoch = sourceCaptureEpochs[srcIdx];
            const bool captureEpochTransition =
                ce::audio::IsAudioCaptureEpochTransition(previousCaptureEpoch, packet.captureEpoch);
            if (captureEpochTransition) {
                const uint64_t requested = src.epochResetRequested->load(std::memory_order_acquire);
                const uint64_t acknowledged = src.epochResetAcknowledged->load(std::memory_order_acquire);
                if (requested != packet.captureEpoch) {
                    if (!FlushCaptureResamplerForEpoch(src, srcIdx, previousCaptureEpoch,
                                                       packet.captureEpoch)) {
                        pendingEpochPackets[srcIdx].push_front(std::move(packet));
                        return false;
                    }
                    src.epochResetRequested->store(packet.captureEpoch, std::memory_order_release);
                    audioDrainSignal.Notify();
                    const uint64_t deferredCaptureEpoch = packet.captureEpoch;
                    pendingEpochPackets[srcIdx].push_back(std::move(packet));
                    gotAnyPacket = true;
                    DLL_Log(
                        "[AudioEpoch] Data arrived without a preceding transition marker; requested "
                        "pull reset and deferred data src=%zu track=%d type=%d epoch=%llu->%llu",
                        srcIdx, src.track, static_cast<int>(src.sourceType),
                        static_cast<unsigned long long>(previousCaptureEpoch),
                        static_cast<unsigned long long>(deferredCaptureEpoch));
                    return false;
                }
                if (acknowledged != packet.captureEpoch) {
                    pendingEpochPackets[srcIdx].push_back(std::move(packet));
                    gotAnyPacket = true;
                    return false;
                }
                // A name-monitored app may exit and return under a new PID many minutes later;
                // fatal/silent-stall recovery also creates a fresh process-loopback stream. The
                // new stream's first QPC is valid in the recording domain, but it is not contiguous
                // with this route's old source-local write cursor. Treat it as a fresh late source
                // so the existing live-join policy overlaps already-encoded silence instead of
                // materializing the absence as a multi-minute ring-buffer gap.
                src.resampler.reset();
                sourceTimestamps[srcIdx] = 0;
                sourceLastPackets[srcIdx] = {};
                const auto epochReadiness =
                    ce::audio::ComputeAudioCaptureEpochReadinessReset(src.bootstrapComplete);
                src.timelineValid = epochReadiness.timelineValid;
                src.isPrimed = epochReadiness.isPrimed;
                // bootstrapComplete stays as it is, and is not written back: the pull owner may just have set it.
                src.sawSyncPendingPackets = false;
                src.startupGapProtectionSamples = 0;
                // The pull side fades the new device in, unless a stop has it follow the old one in the ring.
                src.ingestBoundaryFade.Arm(s.stopDrain ? kEpochJoinFadeSamples : 0);
                src.gapConcealer.Reset();
                // Diagnostics read of a pull-thread-owned cursor: snapshot it under the
                // leaf lock (see audio_fault_accounting.h).
                int64_t trackCursorSnapshot = 0;
                {
                    std::lock_guard<std::mutex> cursorLock(audioCursorSyncMutex);
                    const auto trackCursorIt = trackTimelineSamples.find(src.track);
                    trackCursorSnapshot = trackCursorIt != trackTimelineSamples.end() ? trackCursorIt->second : 0;
                }
                DLL_Log(
                    "[AudioEpoch] Capture owner accepted acknowledged transition src=%zu track=%d type=%d "
                    "process=%s epoch=%llu->%llu requested=%llu acknowledged=%llu trackCursor=%lld "
                    "sourceCursor=%llu bootstrapPreserved=%d; epoch-local capture state reset for live rejoin",
                    srcIdx, src.track, static_cast<int>(src.sourceType),
                    src.config.processName.empty() ? "<none>" : src.config.processName.c_str(),
                    static_cast<unsigned long long>(previousCaptureEpoch),
                    static_cast<unsigned long long>(packet.captureEpoch),
                    static_cast<unsigned long long>(requested), static_cast<unsigned long long>(acknowledged),
                    static_cast<long long>(trackCursorSnapshot),
                    static_cast<unsigned long long>(src.qpcAlignedWrittenSamples),
                    src.bootstrapComplete ? 1 : 0);
            }
            if (packet.captureEpoch != 0) {
                sourceCaptureEpochs[srcIdx] = packet.captureEpoch;
            }
            if (resumedAfterEnd) {
                src.appCaptureRouteEnded->store(false, std::memory_order_release);
                DLL_Log(
                    "[AudioRoute] App capture resumed after ordered end src=%zu track=%d process=%s "
                    "epoch=%llu; old tail preserved before live rejoin",
                    srcIdx, src.track,
                    src.config.processName.empty() ? "<none>" : src.config.processName.c_str(),
                    static_cast<unsigned long long>(packet.captureEpoch));
            }
            // First captured audio for this source: grow its ring buffer to
            // full CFR capacity (deferred for app-audio sources whose target
            // process may never run). The buffer is still empty at this point,
            // so the in-place grow is lossless, and AudioLoop is the only
            // thread touching this buffer, so it is race-free.
            if (src.ringBuffer && src.ringBuffer->GetCapacity() < src.fullRingBufferCapacityFloats) {
                if (src.ringBuffer->EnsureCapacity(src.fullRingBufferCapacityFloats)) {
                    DLL_Log(
                        "[AudioLoop] Grew ring buffer for src %d to full capacity %zu floats on first capture",
                        (int)srcIdx, src.fullRingBufferCapacityFloats);
                }
            }
            const int64_t startQpc100ns = recordingStartSystemQpc100ns.load(std::memory_order_acquire);
            if (sourceTimestamps[srcIdx] == 0 && EndsBeforeStart(packet, startQpc100ns)) {
                const bool playsAlready = src.sourceType == AudioConfig::AppAudio;
                if (playsAlready) {
                    src.sawSyncPendingPackets = true;
                }
                if (!sourceLoggedPreStartDrop[srcIdx]) {
                    DLL_Log(
                        "[AudioLoop] Discarding pre-start packet src=%d packet=%lld start=%lld "
                        "appStartupEvidence=%d",
                        (int)srcIdx, packet.timestamp, static_cast<long long>(startQpc100ns / 10000),
                        playsAlready ? 1 : 0);
                    sourceLoggedPreStartDrop[srcIdx] = true;
                }
                gotAnyPacket = true;
                return false;
            }
        }
    // Whatever becomes of it, a record was taken and more may follow; a stop waits until there is none.
    if (gotPacket)
        gotAnyPacket = true;
    return gotPacket && !packet.data.empty() && !IsHeardThroughAnotherSource(s, packet, srcIdx);
}

// A stop has the worker empty the captures while nobody pulls, so a device change would wait for the pull owner until
// the end, and everything the new device recorded would be missing. The worker takes the hand-over itself: the new
// device's sound follows the old one's in the ring, each at its own position on the timeline.
void MediaEngine::CompleteEpochResetForStop(AudioSource& src, size_t srcIdx) {
    const uint64_t requested = src.epochResetRequested->load(std::memory_order_acquire);
    // The pull owner may have emptied its resampler already; an emptied one must not be fed again.
    if (src.epochSyncTailFlushedGeneration == requested && src.syncResampler && src.syncResampler->IsReady())
        src.syncResampler->Reset();
    src.epochResetAcknowledged->store(requested, std::memory_order_release);
    DLL_Log("[AudioEpoch] Stop drain took over the hand-over src=%zu track=%d generation=%llu ringBuffered=%zu", srcIdx,
            src.track, static_cast<unsigned long long>(requested),
            src.ringBuffer ? src.ringBuffer->GetAvailable() / static_cast<size_t>(std::clamp(src.mixChannels, 1, 8))
                           : 0);
}

// The same endpoint can reach a track through two sources: one follows the Windows default, the other names the device,
// and the default can move onto it at any time. Only one of them is recorded there; the sum would be louder and comb. The
// one that already records the device keeps it, so nothing is audible when the other joins, and the other takes over
// when it stops delivering.
//
// A program that is only wanted where its output is not recorded gives way to a source that hears that output.
bool MediaEngine::IsHeardThroughAnotherSource(AudioLoopState& s, const AudioPacket& packet, size_t srcIdx) {
    if (audioSources[srcIdx].config.onlyWhereOutputIsNot && audioSources[srcIdx].heardEndpoint != 0) {
        const AudioSource& program = audioSources[srcIdx];
        return std::any_of(audioSources.begin(), audioSources.end(), [&](const AudioSource& other) {
            return other.sourceType == AudioConfig::SystemAudio && other.track == program.track &&
                   other.heardEndpoint == program.heardEndpoint;
        });
    }
    if (packet.endpointKey == 0 || packet.sampleRate <= 0 || packet.blockAlign <= 0)
        return false;
    const int track = audioSources[srcIdx].track;
    const uint64_t duration = (packet.data.size() / static_cast<size_t>(packet.blockAlign)) * 10000000ull /
                              static_cast<uint64_t>(packet.sampleRate);
    const auto [entry, first] = s.endpointRecorders.try_emplace({track, packet.endpointKey});
    auto& recorder = entry->second;
    if (first) {
        recorder.source = srcIdx;
    } else if (recorder.source != srcIdx) {
        // Two streams deliver the same moment a little apart, so one packet of lag still counts as delivering.
        if (packet.qpcPosition <= recorder.heardUntil + duration)
            return true;
        DLL_Log("[AudioRoute] track %d: src=%zu takes over a device src=%zu no longer hears", track, srcIdx,
                recorder.source);
        recorder.source = srcIdx;
    }
    recorder.heardUntil = packet.qpcPosition + duration;
    return false;
}
