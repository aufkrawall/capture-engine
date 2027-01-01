// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The API 2.3 telemetry and the hooked target: where the runtime samples them and how one status publication carries
// them (llm-wiki/webui.md, item 8). Everything here runs on the engine thread, inside PublishStatus, so a client that
// reads a snapshot never maps shared memory, waits for a volume or opens a process.
#include "runtime/core/engine_internal.h"

#include "common/config/application_profile.h"
#include "common/config/live_stream_config.h"
#include "common/ipc/shared_defs.h"
#include "common/logging/log_meter.h"
#include "common/logging/logging.h"
#include "common/platform/process_identity.h"
#include "runtime/core/output_volume.h"
#include "runtime/core/runtime_telemetry.h"
#include "runtime/core/session_readings.h"
#include "runtime/core/stuck_gpu_scheduling.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ce::engine {
namespace {

// An absent inject helper is looked for again at most this often: the mapping is a per-process lookup, while the
// readings themselves are atomics inside a mapping that is already open.
constexpr uint64_t kMappingRetryMs = 1000;

// One read-only window on the inject helper: the discovery mapping names it, the helper's own mapping carries the
// capture state. PseudoOverlay::EnsureSharedMemoryMapping maps the same two regions for the desktop overlay; a client
// thread never maps either.
class InjectMapping {
public:
    InjectMapping() = default;
    InjectMapping(const InjectMapping&) = delete;
    InjectMapping& operator=(const InjectMapping&) = delete;
    ~InjectMapping() { Release(); }

    // The capture state as published right now, or null while nothing is hooked. `nowMs` bounds how often an absent
    // helper is looked for; a mapped helper is re-opened as soon as discovery names a different process.
    const SharedMemoryLayout* Current(uint64_t nowMs) {
        if (!shared_) {
            if (openAttempts_ != 0 && nowMs - lastOpenAttemptMs_ < kMappingRetryMs)
                return nullptr;
        } else if (DiscoveryPid() == mappedInjectPid_) {
            return shared_;
        }
        lastOpenAttemptMs_ = nowMs;
        ++openAttempts_;
        Open();
        return shared_;
    }

private:
    // A named mapping, opened for reading and unmapped with the object.
    struct Region {
        HANDLE handle = nullptr;
        void* view = nullptr;
        Region() = default;
        Region(const Region&) = delete;
        Region& operator=(const Region&) = delete;
        ~Region() {
            if (view)
                UnmapViewOfFile(view);
            if (handle)
                CloseHandle(handle);
        }
        bool Open(const wchar_t* name, size_t size) {
            handle = OpenFileMappingW(FILE_MAP_READ, FALSE, name);
            if (!handle)
                return false;
            view = MapViewOfFile(handle, FILE_MAP_READ, 0, 0, size);
            return view != nullptr;
        }
        void Reset() {
            if (view)
                UnmapViewOfFile(view);
            if (handle)
                CloseHandle(handle);
            view = nullptr;
            handle = nullptr;
        }
    };

    uint32_t DiscoveryPid() const {
        const auto* discovery = static_cast<const DiscoveryInfo*>(discovery_.view);
        return discovery ? discovery->GetInjectPid() : 0;
    }

    void Release() {
        shared_ = nullptr;
        mappedInjectPid_ = 0;
        memory_.Reset();
        discovery_.Reset();
    }

    void Open() {
        Release();
        if (!discovery_.Open(SHARED_MEM_DISCOVERY, sizeof(DiscoveryInfo)))
            return;
        const auto* discovery = static_cast<const DiscoveryInfo*>(discovery_.view);
        if (!ValidateDiscoveryInfo(discovery))
            return;
        const uint32_t injectPid = discovery->GetInjectPid();
        if (injectPid == 0)
            return;
        wchar_t name[64]{};
        GenerateSharedMemName(name, 64, injectPid);
        if (!memory_.Open(name, sizeof(SharedMemoryLayout)))
            return;
        auto* memory = static_cast<SharedMemoryLayout*>(memory_.view);
        if (!ValidateSharedMemory(memory)) {
            // A helper of another ABI: its layout means nothing to this build, so nothing is read from it. Reported
            // once per helper and then with the suppressed count, like the other cross-build diagnostics.
            static ce::log_meter::ChangeGate gate;
            if (const auto verdict = gate.Observe(ce::log_meter::FieldKey(injectPid)))
                LogWarn("[RuntimeTelemetry] inject %u publishes an incompatible shared memory layout (+%llu unchanged)",
                        injectPid, static_cast<unsigned long long>(verdict.suppressed));
            return;
        }
        mappedInjectPid_ = injectPid;
        shared_ = memory;
    }

    Region discovery_;
    Region memory_;
    SharedMemoryLayout* shared_ = nullptr;
    uint32_t mappedInjectPid_ = 0;
    uint64_t lastOpenAttemptMs_ = 0;
    uint32_t openAttempts_ = 0;
};

// Copies a name into a snapshot's fixed field, cut at a UTF-8 character boundary: a continuation byte (10xxxxxx) never
// starts one, so a name longer than the field loses whole characters instead of ending in a broken sequence.
void StoreName(char (&field)[kTargetNameLength], const std::string& text) {
    std::memset(field, 0, kTargetNameLength);
    size_t length = text.size() < kTargetNameLength - 1 ? text.size() : kTargetNameLength - 1;
    if (length < text.size()) {
        while (length > 0 && (static_cast<unsigned char>(text[length]) & 0xC0) == 0x80)
            --length;
    }
    if (length > 0)
        std::memcpy(field, text.data(), length);
}

// Two snapshots' names are equal when their whole fields are: StoreName zero-fills what a name does not use, so the
// fixed buffers compare byte for byte.
bool SameName(const char* lhs, const char* rhs) {
    return std::memcmp(lhs, rhs, kTargetNameLength) == 0;
}

bool SameReadings(const RecordingReadings& lhs, const RecordingReadings& rhs) {
    return lhs.elapsedUs == rhs.elapsedUs && lhs.bytes == rhs.bytes && lhs.bitrateKbps == rhs.bitrateKbps &&
           lhs.framesDropped == rhs.framesDropped && lhs.framesRepeated == rhs.framesRepeated &&
           lhs.replayFillPermille == rhs.replayFillPermille && lhs.outputFreeBytes == rhs.outputFreeBytes &&
           lhs.audioWarnings == rhs.audioWarnings;
}

// An unchanged PID keeps its place and keeps its recorded identity; only its live readings are refreshed, so the
// publication path compares the two snapshots instead of treating every FPS change as a new target.
bool SameTarget(const TargetSnapshot& lhs, const TargetSnapshot& rhs) {
    return lhs.pid == rhs.pid && SameName(lhs.processName, rhs.processName) &&
           SameName(lhs.profileName, rhs.profileName) && lhs.graphicsApi == rhs.graphicsApi &&
           lhs.fgKind == rhs.fgKind && lhs.fgFactor == rhs.fgFactor && lhs.fpsMilli == rhs.fpsMilli &&
           lhs.injected == rhs.injected && lhs.overlayVisible == rhs.overlayVisible &&
           lhs.benchmarkActive == rhs.benchmarkActive;
}

// Stores one sampled target. `EngineShared::mutex` is held; the ring only ever sees a real process, so a gap between
// two hooked games keeps the history of both.
void PublishTarget(EngineShared& shared, const TargetSnapshot& sample) {
    shared.target = sample;
    if (sample.pid != 0)
        shared.recentTargets.Touch(sample);
}

// The inject helper's published capture state, read through a mapping this object owns.
class InjectTelemetrySource final : public TelemetrySource {
public:
    InjectTelemetrySource() : clock_(SystemClock()) {}

    void Sample(const AppConfig& config, TelemetrySample& out) override {
        out = TelemetrySample{};
        const uint64_t nowMs = clock_.nowMs ? clock_.nowMs() : GetTickCount64();
        const SharedMemoryLayout* memory = mapping_.Current(nowMs);
        if (memory) {
            // The session's figures need no hooked game: a desktop, a window, an audio-only recording and the replay
            // buffer publish theirs in the same place.
            out.recordings = session_.Read(memory->runtimeState, config, nowMs);
            if (const uint32_t pid = memory->GetSourcePid(); pid != 0)
                out.target = DescribeTarget(*memory, config, pid, nowMs);
        }
        out.gpuSchedulingStuck = gpuScheduling_.Since(
            memory && memory->runtimeState.gpuSchedulingStuck.load(std::memory_order_acquire) != 0);
        // The output volume is the runtime's own setting, so its free space is reported with or without a session. A
        // live-stream target names an ingest endpoint, not a folder: it has no volume to report.
        if (!ce::live_stream::IsLiveStreamTarget(config.video.outputDir))
            out.recordings.outputFreeBytes =
                volume_.FreeBytes(config.video.outputDir, out.recordings.elapsedUs > 0, nowMs);
    }

private:
    // The identity and the profile are resolved when the hooked PID appears, not per sample: opening a process and
    // matching the profile selectors are the two expensive parts of a target sample.
    TargetSnapshot DescribeTarget(const SharedMemoryLayout& memory, const AppConfig& config, uint32_t pid,
                                  uint64_t nowMs) {
        TargetSnapshot target;
        target.pid = pid;
        if (identityPid_ != pid) {
            identityPid_ = pid;
            const ce::process::ProcessIdentityResult identity = ce::process::QueryProcessIdentity(pid);
            StoreName(processName_, identity.imageName);
            StoreName(profileName_, MatchProfile(config, identity));
        }
        std::memcpy(target.processName, processName_, kTargetNameLength);
        std::memcpy(target.profileName, profileName_, kTargetNameLength);
        const CaptureState& state = memory.runtimeState;
        target.overlayVisible = state.HasRuntimeFlag(kCaptureRuntimeFlagInjectOverlayActive);
        // Frame generation is published by the hook that detects the DLSS FG API in the target process; nothing
        // publishes an FSR, XeFG or Smooth Motion state, so those stay CE_FG_NONE.
        const ce::dlss_fg_publication::Snapshot fg = memory.dlssState.ReadFGStateForProcess(
            pid, state.vulkanLayerClaim.load(std::memory_order_acquire));
        if (fg.active && fg.multiplier >= 2) {
            target.fgKind = CE_FG_DLSS;
            target.fgFactor = static_cast<uint32_t>(fg.multiplier);
        }
        // The graphics API and the presented rate come from one PID-scoped publication of the hook
        // (CaptureState::injectTarget, fed from every API's overlay frame), read with the same Vulkan claim as the FG
        // state. A game whose hook publishes nothing (an old hook build, no overlay frame yet) keeps the documented
        // "not reported" 0 for both, as does a rate older than ce::target_telemetry::kRateMaxAgeMs.
        const ce::target_telemetry::Snapshot published = state.injectTarget.ReadForProcess(
            pid, state.vulkanLayerClaim.load(std::memory_order_acquire), static_cast<uint32_t>(nowMs));
        target.graphicsApi = static_cast<int32_t>(published.graphicsApi);
        target.fpsMilli = published.fpsMilli;
        // A target exists only once the hook has connected inside the game and published its own PID to the shared
        // memory (hook/runtime/main_hookthread.cpp), so the hook is inside this process: injected is 1, not a
        // "not measured" 0 that would send a client gating on it down the wrong branch.
        target.injected = true;
        return target;
    }

    // The application profile the settings route this process to, resolved by the same selector policy the config
    // loader and media use. Empty means the global profile.
    static std::string MatchProfile(const AppConfig& config, const ce::process::ProcessIdentityResult& identity) {
        const ProcessTargetIdentity targetIdentity{identity.imageName, identity.imagePath};
        const ApplicationProfile* profile =
            FindApplicationProfileForProcessIdentity(config.applicationProfiles, targetIdentity);
        return profile ? profile->Name() : std::string();
    }

    Clock clock_;
    InjectMapping mapping_;
    SessionReadings session_;
    StuckGpuScheduling gpuScheduling_;
    OutputVolume volume_;
    // The last hooked process's identity, resolved once per PID and kept cut to the snapshot's name fields.
    uint32_t identityPid_ = 0;
    char processName_[kTargetNameLength] = {};
    char profileName_[kTargetNameLength] = {};
};

}  // namespace

std::unique_ptr<TelemetrySource> MakeInjectTelemetrySource() {
    return std::make_unique<InjectTelemetrySource>();
}

// One status publication: the recording state, the helper counters, the API 2.3 readings and the hooked target, all
// stored under the shared mutex. The sample is taken before the lock so no client ever waits on a mapping or a disk
// query, and an unchanged sample publishes nothing (the readings are compared like every other field).
void Engine::PublishStatus() {
    if (!children_)
        return;
    const uint32_t helpers = HelpersReady();
    const uint32_t finalizing = children_->FinalizingCount();
    TelemetrySample sample;
    if (telemetry_)
        telemetry_->Sample(parts_.settings->Current(), sample);
    const bool streamingAvailable = ce::live_stream::StreamingOffered(parts_.settings->Current());
    const RecordingRepair repair = RepairState();
    std::lock_guard<std::mutex> lock(shared_.mutex);
    StatusSnapshot& status = shared_.status;
    const bool targetChanged = !SameTarget(shared_.target, sample.target);
    if (!targetChanged && status.recordingState == publishedRecordingState_ &&
        status.recordingMode == publishedRecordingMode_ && status.recordingId == publishedRecordingId_ &&
        status.helpersReady == helpers && status.settingsRevision == settingsRevision_ &&
        status.finalizingCount == finalizing && status.streamingAvailable == streamingAvailable &&
        status.gpuSchedulingStuck == sample.gpuSchedulingStuck && status.recordingRepair == repair &&
        SameReadings(status.recording, sample.recordings))
        return;
    status.recordingState = publishedRecordingState_;
    status.recordingMode = publishedRecordingMode_;
    status.recordingId = publishedRecordingId_;
    status.helpersReady = helpers;
    status.settingsRevision = settingsRevision_;
    status.finalizingCount = finalizing;
    status.recording = sample.recordings;
    status.streamingAvailable = streamingAvailable;
    status.gpuSchedulingStuck = sample.gpuSchedulingStuck;
    status.recordingRepair = repair;
    if (targetChanged)
        PublishTarget(shared_, sample.target);
    ++status.publication;
}

}  // namespace ce::engine
