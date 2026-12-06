// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The API 2.3 telemetry and the hooked target: where the runtime samples them and how one status publication carries
// them (llm-wiki/webui.md, item 8). Everything here runs on the engine thread, inside PublishStatus, so a client that
// reads a snapshot never maps shared memory, queries a volume or opens a process.
#include "runtime/core/engine_internal.h"

#include "common/capture/reserved_capture_output.h"
#include "common/config/application_profile.h"
#include "common/config/live_stream_config.h"
#include "common/ipc/shared_defs.h"
#include "common/logging/log_meter.h"
#include "common/logging/logging.h"
#include "common/platform/process_identity.h"
#include "runtime/core/runtime_telemetry.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>

namespace ce::engine {
namespace {

// An absent inject helper is looked for again at most this often: the mapping is a per-process lookup, while the
// readings themselves are atomics inside a mapping that is already open.
constexpr uint64_t kMappingRetryMs = 1000;
// Free space is a disk query, so the volume's answer is reused for this long (and again after a settings change).
constexpr uint64_t kOutputFreeRefreshMs = 5000;
// A publication above this is not a frame rate but a value that has not settled; it would overflow the milli field.
constexpr double kMaxPlausibleFps = 100000.0;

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

// The configured output folder resolved to an absolute path. Nothing here reaches the filesystem: the folder itself
// belongs to media (ResolveCaptureDirectory creates it when a recording starts), and the free space query asks only
// the volume root that MeasurableVolumeRoot reads out of this path, so a runtime that never records creates nothing
// on a user's disk.
std::filesystem::path OutputDirectory(const std::string& configuredDirectory) {
    const std::filesystem::path packageDirectory = ce::capture_output::GetPackageDirectory();
    if (configuredDirectory.empty())
        return packageDirectory;
    std::filesystem::path directory(configuredDirectory);
    const std::wstring original = directory.wstring();
    const std::wstring expanded = ce::capture_output::ExpandConfiguredPathReferences(original);
    if (expanded != original)
        directory = std::filesystem::path(expanded);
    if (directory.is_relative())
        directory = packageDirectory / directory;
    return directory;
}

// Both separators Windows accepts. A path may be written with either one, so every check below compares against this
// instead of against the backslash spelling alone.
bool IsPathSeparator(wchar_t character) {
    return character == L'\\' || character == L'/';
}

// True when a drive root can be queried without waiting on a network name resolution. GetDiskFreeSpaceExW on a share
// that has gone away waits for the SMB timeout, and this query runs on the engine thread inside the status
// publication, where that wait would stall recording, commands and shutdown.
bool DriveIsMeasurable(const std::filesystem::path& root) {
    const UINT type = GetDriveTypeW(root.c_str());
    // DRIVE_REMOTE is a mapped drive letter: its type comes from the local mount table, but the free space query
    // itself travels over SMB. DRIVE_NO_ROOT_DIR counts as remote here for the same reason, because it is what a
    // share root reports when the root name is a server rather than a mounted volume: querying such a path resolves
    // that server name over the network and waits exactly as a dead mapped drive would.
    return type != DRIVE_REMOTE && type != DRIVE_NO_ROOT_DIR;
}

// The root the free space query may ask, or an empty path when it must not ask at all.
//
// The root name is read here instead of being taken from std::filesystem::path::root_path(), because that parse
// answers \\?\ (four characters) for every extended-length path: it drops the drive or volume that follows, so
// a local \\?\C:\Captures would read as "not measured" and the UNC comparison would be unreachable. The
// extended prefixes are therefore read first, and the root that follows each one is classified directly.
std::filesystem::path MeasurableVolumeRoot(const std::filesystem::path& directory) {
    const std::wstring text = directory.wstring();
    // An extended-length prefix wraps a drive, a volume GUID or a share: only the UNC form is on the network.
    if (text.size() >= 4 && IsPathSeparator(text[0]) && IsPathSeparator(text[1]) && text[2] == L'?' &&
        IsPathSeparator(text[3])) {
        const std::wstring rest = text.substr(4);
        if (rest.size() >= 4 && rest.compare(0, 3, L"UNC") == 0 && IsPathSeparator(rest[3]))
            return {};  // \\?\UNC\server\share: the extended spelling of \\server\share
        if (rest.empty() || IsPathSeparator(rest[0]))
            return {};  // a prefix with no root name after it names no volume
        // The query keeps the prefix, because GetDiskFreeSpaceExW accepts \\?\C:\ and needs it for a volume
        // GUID.
        // The drive letter is still a mount the query travels through, so it faces the same remote decision as a
        // plain C:\ does; a volume GUID names one volume of this machine and is local by construction.
        const std::size_t end = rest.find_first_of(L"\\/");
        const std::wstring rootName = end == std::wstring::npos ? rest + L'\\' : rest.substr(0, end + 1);
        if (rootName.size() >= 2 && rootName[1] == L':' && !DriveIsMeasurable(std::filesystem::path(rootName)))
            return {};
        return std::filesystem::path(text.substr(0, 4) + rootName);
    }
    // //server/share is the same share as \\server\share, and Windows accepts either spelling: the leading
    // separator pair decides here, so a forward-slash UNC root is recognised as the network path it is.
    if (text.size() >= 2 && IsPathSeparator(text[0]) && IsPathSeparator(text[1]))
        return {};  // a UNC root only answers over SMB, so it is never measured here
    const std::filesystem::path root = directory.root_path();
    // A root without its separator (a bare drive letter, a relative folder) names no volume to ask about.
    if (root.empty() || root.root_directory().empty())
        return {};
    if (!DriveIsMeasurable(root))
        return {};
    return root;
}

// The free space of the volume the output folder lives on; 0 when the volume is not measured (see
// MeasurableVolumeRoot), refuses the query or was unmounted.
uint64_t FreeBytesOf(const std::filesystem::path& directory) {
    const std::filesystem::path root = MeasurableVolumeRoot(directory);
    if (root.empty())
        return 0;
    ULARGE_INTEGER available{};
    if (!GetDiskFreeSpaceExW(root.c_str(), &available, nullptr, nullptr))
        return 0;
    return available.QuadPart;
}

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
           lhs.replayFillPermille == rhs.replayFillPermille && lhs.outputFreeBytes == rhs.outputFreeBytes;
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
        // The output volume is the runtime's own setting, so its free space is reported whether or not a game is
        // hooked; the readings that need a live session stay 0 without one.
        out.recordings.outputFreeBytes = OutputFreeBytes(config, nowMs);
        const SharedMemoryLayout* memory = mapping_.Current(nowMs);
        if (!memory)
            return;  // no helper: nothing is hooked and no recording is live
        const uint32_t pid = memory->GetSourcePid();
        if (pid == 0)
            return;  // the helper runs but no hook has connected to a target yet
        out.recordings = ReadRecordings(memory->runtimeState, config, nowMs, out.recordings.outputFreeBytes);
        out.target = DescribeTarget(*memory, config, pid);
    }

private:
    static uint32_t ReplayFillPermille(const CaptureState& state, const AppConfig& config) {
        if (!state.HasRuntimeFlag(kCaptureRuntimeFlagReplayBufferActive))
            return 0;
        const uint64_t lengthMs = static_cast<uint64_t>(config.replayBuffer.durationSeconds) * 1000ULL;
        if (lengthMs == 0)
            return 0;
        const uint64_t bufferedMs = state.replayBufferedMs.load(std::memory_order_relaxed);
        return static_cast<uint32_t>((std::min)(1000ULL, bufferedMs * 1000ULL / lengthMs));
    }

    // `outputFreeBytes` is the volume's reading, which needs no session. The counters below it still hold the last
    // recording's values after a stop, so they are reported only while a session is live.
    static RecordingReadings ReadRecordings(const CaptureState& state, const AppConfig& config, uint64_t nowMs,
                                            uint64_t outputFreeBytes) {
        RecordingReadings readings;
        readings.outputFreeBytes = outputFreeBytes;
        // Media stamps the live transition with GetTickCount64, the clock the elapsed time is measured against.
        const int64_t liveSince = state.recordingStartTime.load(std::memory_order_acquire);
        if (liveSince <= 0 || nowMs < static_cast<uint64_t>(liveSince))
            return readings;
        readings.elapsedUs = static_cast<int64_t>(nowMs - static_cast<uint64_t>(liveSince)) * 1000;
        readings.framesDropped = state.hostDroppedFrames.load(std::memory_order_relaxed);
        readings.framesRepeated = state.duplicateFrames.load(std::memory_order_relaxed);
        readings.replayFillPermille = ReplayFillPermille(state, config);
        return readings;
    }

    uint64_t OutputFreeBytes(const AppConfig& config, uint64_t nowMs) {
        const std::string& configured = config.video.outputDir;
        // A live-stream target names an ingest endpoint, not a folder: it has no volume to report.
        if (ce::live_stream::IsLiveStreamTarget(configured))
            return 0;
        if (freeAttempts_ != 0 && configured == freeDirectory_ && nowMs - freeAttemptMs_ < kOutputFreeRefreshMs)
            return freeBytes_;
        freeAttempts_ = 1;
        freeAttemptMs_ = nowMs;
        freeDirectory_ = configured;
        freeBytes_ = FreeBytesOf(OutputDirectory(configured));
        return freeBytes_;
    }

    // The identity and the profile are resolved when the hooked PID appears, not per sample: opening a process and
    // matching the profile selectors are the two expensive parts of a target sample.
    TargetSnapshot DescribeTarget(const SharedMemoryLayout& memory, const AppConfig& config, uint32_t pid) {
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
        // The Vulkan layer publishes the presented rate; no other hook publishes one, so a DX title reports 0.
        const double fps = state.currentFPS.load(std::memory_order_relaxed);
        if (fps > 0.0 && fps <= kMaxPlausibleFps)
            target.fpsMilli = static_cast<uint32_t>(std::lround(fps * 1000.0));
        // A target exists only once the hook has connected inside the game and published its own PID to the shared
        // memory (hook/runtime/main_hookthread.cpp), so the hook is inside this process: injected is 1, not a
        // "not measured" 0 that would send a client gating on it down the wrong branch.
        target.injected = true;
        // The graphics API label lives inside the hook (hook/runtime/graphics_api_identity.h) and is published
        // nowhere, so it stays at its documented "not reported" value until hook/ publishes it; inventing it here
        // would invent the data.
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
    // The last hooked process's identity, resolved once per PID and kept cut to the snapshot's name fields.
    uint32_t identityPid_ = 0;
    char processName_[kTargetNameLength] = {};
    char profileName_[kTargetNameLength] = {};
    // The cached free space of the output volume.
    std::string freeDirectory_;
    uint64_t freeBytes_ = 0;
    uint64_t freeAttemptMs_ = 0;
    uint32_t freeAttempts_ = 0;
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
    std::lock_guard<std::mutex> lock(shared_.mutex);
    StatusSnapshot& status = shared_.status;
    const bool targetChanged = !SameTarget(shared_.target, sample.target);
    if (!targetChanged && status.recordingState == publishedRecordingState_ &&
        status.recordingMode == publishedRecordingMode_ && status.recordingId == publishedRecordingId_ &&
        status.helpersReady == helpers && status.settingsRevision == settingsRevision_ &&
        status.finalizingCount == finalizing && SameReadings(status.recording, sample.recordings))
        return;
    status.recordingState = publishedRecordingState_;
    status.recordingMode = publishedRecordingMode_;
    status.recordingId = publishedRecordingId_;
    status.helpersReady = helpers;
    status.settingsRevision = settingsRevision_;
    status.finalizingCount = finalizing;
    status.recording = sample.recordings;
    if (targetChanged)
        PublishTarget(shared_, sample.target);
    ++status.publication;
}

}  // namespace ce::engine
