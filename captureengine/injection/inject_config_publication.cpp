#include "inject_config_publication.h"
#include "common/platform/thread_label.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/config/config.h"
#include "common/overlay/inject_overlay_policy.h"
#include "common/logging/logging.h"
#include "common/platform/process_identity.h"
#include "common/ipc/shared_defs.h"
#include "common/ipc/selector_policy_mapping.h"
#include "common/ipc/session_ipc_security.h"
#include "common/graphics/vulkan_layer_target_list.h"
#include "inject_config.h"
#include "common/config/live_stream_config.h"

namespace {

// A resolved config plus the target name it was resolved for. The map is keyed
// by the lowercased name; the original spelling is kept so a reload can redo the
// resolve with exactly the string the first resolve used.
struct ResolvedTargetConfig {
    std::string targetProcess;
    std::string targetPath;
    AppConfig config;
};

struct WarmTarget {
    std::string process;
    std::string path;
};

// Every shared config publication is serialized here. The overlay-config
// seqlock permits one writer, while injection workers, IPC commands, and hook
// source transitions can all publish from different threads.
struct PublicationState {
    std::mutex mutex;
    std::string configPath;
    // The package directory the benchmark folder resolves from (active code page), not the executable's.
    std::string packageDir;
    AppConfig baseConfig;
    std::string targetProcess;
    std::string targetPath;
    OverlayVisibilityOverride overlayVisibility;
    bool streamOutput = false;  // the current or next session is a live stream (SetPublicationStreamOutput)
    std::unordered_map<std::string, ResolvedTargetConfig> resolvedTargetConfigs;

    // Prewarming state. Bumped by every SetPublicationBaseConfig so a resolve
    // that finishes after a newer base config arrived is discarded instead of
    // seeding the cache with a stale profile.
    uint64_t configGeneration = 0;
    std::deque<WarmTarget> warmQueue;
    std::condition_variable warmSignal;
    std::thread warmWorker;
    bool warmStop = false;

    ~PublicationState() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (!warmWorker.joinable()) {
                warmStop = true;
                return;
            }
            warmStop = true;
            warmQueue.clear();
        }
        warmSignal.notify_all();
        warmWorker.join();
    }
};

PublicationState& Publication() {
    static PublicationState state;
    return state;
}

std::string NormalizeTargetProcessName(const std::string& processName) {
    return ce::utf8::AsciiLowerCopy(processName);
}

std::string TargetConfigCacheKey(const std::string& processName, const std::string& processPath) {
    return NormalizeTargetProcessName(processName) + "\n" +
           ce::config::NormalizeSelectorPath(std::string_view(processPath));
}

AppConfig ResolveActiveConfigLocked(SharedMemoryLayout* sharedMemory, std::string& targetProcessOut) {
    std::string hookSourceProcess;
    std::string hookSourcePath;
    if (sharedMemory) {
        const uint32_t sourcePid = sharedMemory->GetSourcePid();
        if (sourcePid != 0) {
            const ce::process::ProcessIdentityResult identity = GetProcessIdentityFromPID(sourcePid);
            hookSourceProcess = identity.imageName;
            hookSourcePath = identity.imagePath;
        }
    }

    PublicationState& publication = Publication();
    const bool usePublishedTarget = !publication.targetProcess.empty();
    const std::string targetPath = usePublishedTarget ? publication.targetPath : hookSourcePath;
    targetProcessOut = ResolveActiveTargetProcessName(publication.targetProcess, hookSourceProcess);
    if (targetProcessOut.empty()) {
        return publication.baseConfig;
    }

    const std::string effectivePath = publication.baseConfig.hasProcessPathSelectors ? targetPath : std::string{};
    const std::string cacheKey = TargetConfigCacheKey(targetProcessOut, effectivePath);
    const auto cached = publication.resolvedTargetConfigs.find(cacheKey);
    if (cached != publication.resolvedTargetConfigs.end()) {
        LogDebug("[Inject] Reusing resolved target config: target=%s", targetProcessOut.c_str());
        return cached->second.config;
    }

    AppConfig resolved =
        ResolveTargetConfig(publication.configPath, publication.baseConfig, targetProcessOut, effectivePath);
    publication.resolvedTargetConfigs.emplace(cacheKey, ResolvedTargetConfig{targetProcessOut, targetPath, resolved});
    LogDebug("[Inject] Cached resolved target config: target=%s", targetProcessOut.c_str());
    return resolved;
}

void PublishConfigLocked(SharedMemoryLayout* sharedMemory, const AppConfig& resolved,
                         const std::string& targetProcess, const char* reason) {
    LogDebug("[Inject] Publishing config: target=%s overlayOverride=%d overlayVisible=%d source=%s",
             targetProcess.empty() ? "<none>" : targetProcess.c_str(),
             Publication().overlayVisibility.active ? 1 : 0, resolved.overlay.showOverlay ? 1 : 0,
             reason ? reason : "unknown");
    UpdateSharedMemoryFromConfig(sharedMemory, resolved, Publication().packageDir);
    if (sharedMemory) {
        strncpy(sharedMemory->benchmark.profileName, targetProcess.c_str(),
                sizeof(sharedMemory->benchmark.profileName) - 1);
        sharedMemory->benchmark.profileName[sizeof(sharedMemory->benchmark.profileName) - 1] = '\0';
    }
}

void PublishResolvedConfigLocked(SharedMemoryLayout* sharedMemory, const char* reason) {
    std::string targetProcess;
    AppConfig resolved = ResolveActiveConfigLocked(sharedMemory, targetProcess);
    ApplyOverlayVisibility(Publication().overlayVisibility, resolved);
    if (Publication().streamOutput)
        ce::live_stream::SelectStreamOutput(resolved);
    PublishConfigLocked(sharedMemory, resolved, targetProcess, reason);
}

// Prewarms the resolved-config cache for every whitelisted target, so the
// injector's pre-LoadLibrary publish (which carries ngx_ota mode) is a cache hit
// and adds no discovery latency.
//
// This runs on its own thread because each entry is a full ReadLiteralIniValue
// pass over config.ini. Doing all of them inline used to cost ~4.9 s for 27
// whitelisted games, and SetPublicationBaseConfig is called from the inject
// child's ReloadConfig handler, which the controller waits on for at most 1 s
// before declaring the channel broken and respawning this process. A sharpen-only
// config save therefore tore the host out from under a running game's hook for
// ~7 s (session 20260920_192913). The warm-up is an optimization, never a
// correctness requirement: ResolveActiveConfigLocked still resolves and caches
// any target the sweep has not reached yet.
void PublicationWarmupLoop(std::shared_ptr<ce::log::Sink> logSink) {
    ce::platform::NameCurrentThread("CE inject publish warmup");
    ce::log::SinkScope threadLog(std::move(logSink));
    PublicationState& publication = Publication();
    std::unique_lock<std::mutex> lock(publication.mutex);
    // One summary line per sweep; each resolve itself runs quiet (ScopedQuietConfigLog), because
    // LoadConfig's narrative is the same base file once per whitelisted target.
    uint64_t sweepGeneration = UINT64_MAX;
    size_t sweepResolved = 0;
    ULONGLONG sweepStartMs = 0;
    for (;;) {
        publication.warmSignal.wait(lock,
                                    [&] { return publication.warmStop || !publication.warmQueue.empty(); });
        if (publication.warmStop)
            return;

        const uint64_t generation = publication.configGeneration;
        if (generation != sweepGeneration) {
            sweepGeneration = generation;
            sweepResolved = 0;
            sweepStartMs = GetTickCount64();
        }
        const WarmTarget target = std::move(publication.warmQueue.front());
        publication.warmQueue.pop_front();
        const std::string effectivePath = publication.baseConfig.hasProcessPathSelectors ? target.path : std::string{};
        const std::string cacheKey = TargetConfigCacheKey(target.process, effectivePath);
        if (target.process.empty() ||
            publication.resolvedTargetConfigs.find(cacheKey) != publication.resolvedTargetConfigs.end())
            continue;

        const std::string configPath = publication.configPath;
        const AppConfig baseConfig = publication.baseConfig;

        // Never hold the publication mutex across a resolve: an injection or
        // hotkey publish would then queue behind the whole sweep.
        lock.unlock();
        AppConfig resolved;
        bool resolveSucceeded = false;
        try {
            ScopedQuietConfigLog quiet;
            resolved = ResolveTargetConfig(configPath, baseConfig, target.process, effectivePath);
            resolveSucceeded = true;
        } catch (const std::exception& error) {
            LogWarn("[Inject] Failed to prewarm config for target %s: %s", target.process.c_str(), error.what());
        } catch (...) {
            LogWarn("[Inject] Unknown exception while prewarming config for target %s", target.process.c_str());
        }
        lock.lock();

        if (!resolveSucceeded)
            continue;

        // A newer base config queued its own sweep; this result describes the
        // previous file.
        if (publication.configGeneration != generation)
            continue;
        publication.resolvedTargetConfigs.emplace(
            cacheKey, ResolvedTargetConfig{target.process, target.path, std::move(resolved)});
        ++sweepResolved;
        if (publication.warmQueue.empty()) {
            LogInfo("[Inject] Prewarmed %zu target configs in %llu ms (config generation %llu)", sweepResolved,
                    static_cast<unsigned long long>(GetTickCount64() - sweepStartMs),
                    static_cast<unsigned long long>(generation));
        }
    }
}

void QueueWarmTargetLocked(PublicationState& publication, const std::string& target, const std::string& path = {}) {
    if (target.empty())
        return;
    publication.warmQueue.push_back(WarmTarget{target, path});
}

}  // namespace

ce::process::ProcessIdentityResult GetProcessIdentityFromPID(DWORD pid) {
    const ce::process::ProcessIdentityResult identity = ce::process::QueryProcessIdentity(pid);
    if (!identity) {
        static std::atomic<uint32_t> failureLogs{0};
        if (failureLogs.fetch_add(1, std::memory_order_relaxed) < 16) {
            LogDebug("[Identity] Limited process-identity query failed (pid=%lu error=%lu)",
                     static_cast<unsigned long>(pid), identity.error);
        }
    }
    return identity;
}

std::string GetProcessNameFromPID(DWORD pid) {
    return GetProcessIdentityFromPID(pid).imageName;
}

std::string GetProcessPathFromPID(DWORD pid) {
    return GetProcessIdentityFromPID(pid).imagePath;
}

void ClearPublicationTarget() {
    PublicationState& publication = Publication();
    std::lock_guard<std::mutex> lock(publication.mutex);
    publication.targetProcess.clear();
    publication.targetPath.clear();
}

void SetPublicationBaseConfig(const std::string& configPath, const AppConfig& baseConfig,
                              const std::string& packageDir) {
    PublicationState& publication = Publication();
    std::lock_guard<std::mutex> lock(publication.mutex);
    publication.configPath = configPath;
    publication.packageDir = packageDir;
    publication.baseConfig = baseConfig;
    publication.overlayVisibility = {};
    ++publication.configGeneration;

    // Every cached resolve describes the previous file, so none of them survive.
    // Requeueing them ahead of the rest of the whitelist puts the targets this
    // process is actually publishing for at the front of the sweep.
    std::deque<WarmTarget> warmQueue;
    for (auto& entry : publication.resolvedTargetConfigs) {
        if (!entry.second.targetProcess.empty()) {
            warmQueue.push_back(WarmTarget{std::move(entry.second.targetProcess), std::move(entry.second.targetPath)});
        }
    }
    publication.resolvedTargetConfigs.clear();
    publication.warmQueue = std::move(warmQueue);

    if (configPath.empty() || publication.warmStop) {
        publication.warmQueue.clear();
        return;
    }

    // Path selectors cannot be prewarmed without the real image path. Known
    // targets from the previous cache were queued above with their identities;
    // fresh path targets resolve on first use and are warmed on later reloads.
    if (!baseConfig.hasProcessPathSelectors) {
        for (const auto& entry : baseConfig.gameWhitelist)
            QueueWarmTargetLocked(publication, entry.pattern);
        for (const auto& entry : baseConfig.overlayWhitelist)
            QueueWarmTargetLocked(publication, entry.pattern);
    }

    if (!publication.warmWorker.joinable())
        publication.warmWorker = std::thread(PublicationWarmupLoop, ce::log::CurrentSink());
    publication.warmSignal.notify_all();
}

void StopPublicationWarmup() {
    PublicationState& publication = Publication();
    {
        std::lock_guard<std::mutex> lock(publication.mutex);
        publication.warmStop = true;
        publication.warmQueue.clear();
        if (!publication.warmWorker.joinable()) {
            publication.warmStop = false;
            return;
        }
    }
    publication.warmSignal.notify_all();
    publication.warmWorker.join();
    // The role that published is gone. A later run of the role in this process (a restarted thread-hosted inject
    // role, or a recreated runtime, DR-38) publishes again and starts its own prewarm.
    std::lock_guard<std::mutex> lock(publication.mutex);
    publication.warmStop = false;
}

bool PublicationWarmupRunningForTesting() {
    PublicationState& publication = Publication();
    std::lock_guard<std::mutex> lock(publication.mutex);
    return publication.warmWorker.joinable();
}

void PublishResolvedConfig(SharedMemoryLayout* sharedMemory, const char* reason) {
    std::lock_guard<std::mutex> lock(Publication().mutex);
    PublishResolvedConfigLocked(sharedMemory, reason);
}

void SetPublicationStreamOutput(SharedMemoryLayout* sharedMemory, bool stream) {
    PublicationState& publication = Publication();
    std::lock_guard<std::mutex> lock(publication.mutex);
    if (publication.streamOutput == stream)
        return;
    publication.streamOutput = stream;
    if (!sharedMemory)
        return;
    std::string targetProcess;
    AppConfig resolved = ResolveActiveConfigLocked(sharedMemory, targetProcess);
    if (stream)
        ce::live_stream::SelectStreamOutput(resolved);
    // Only the cadence differs between the two outputs: a full publication would make the hook re-apply every
    // graphics override at a recording start.
    sharedMemory->fpsLimiter.SetCaptureFps(resolved.video.fps);
    sharedMemory->fpsLimiter.SetUseVFR(resolved.video.useVFR);
    LogInfo("[Inject] Capture cadence published for a %s: fps=%d vfr=%d", stream ? "stream" : "recording",
            resolved.video.fps, resolved.video.useVFR ? 1 : 0);
}

void PublishResolvedConfigForTarget(SharedMemoryLayout* sharedMemory, const std::string& targetProcessName,
                                    const char* reason) {
    PublishResolvedConfigForTarget(sharedMemory, targetProcessName, {}, reason);
}

void PublishResolvedConfigForTarget(SharedMemoryLayout* sharedMemory, const std::string& targetProcessName,
                                    const std::string& targetProcessPath, const char* reason) {
    PublicationState& publication = Publication();
    std::lock_guard<std::mutex> lock(publication.mutex);
    if (!targetProcessName.empty()) {
        publication.targetProcess = targetProcessName;
        publication.targetPath = targetProcessPath;
    }
    PublishResolvedConfigLocked(sharedMemory, reason);
}

bool TogglePublishedOverlayVisibility(SharedMemoryLayout* sharedMemory) {
    PublicationState& publication = Publication();
    std::lock_guard<std::mutex> lock(publication.mutex);
    std::string targetProcess;
    AppConfig resolved = ResolveActiveConfigLocked(sharedMemory, targetProcess);
    // Flip the resolved target state so a profile-level override cannot turn
    // the first press into a no-op or disappear on the next publication.
    publication.overlayVisibility =
        ToggleOverlayVisibility(publication.overlayVisibility, resolved.overlay.showOverlay);
    ApplyOverlayVisibility(publication.overlayVisibility, resolved);
    PublishConfigLocked(sharedMemory, resolved, targetProcess, "hotkey:toggle-overlay");
    return publication.overlayVisibility.showOverlay;
}

// Persists the injection whitelist in CE's per-user registry key, for the
// Vulkan layer's negotiation-time decision while no host is running
// (vulkan_layer_target_list.h). Written only when the contents change.
static void PersistVulkanLayerTargetList(const std::vector<std::string>& names) {
    std::vector<std::wstring> wideNames;
    wideNames.reserve(names.size());
    for (const std::string& name : names) {
        const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(),
                                               static_cast<int>(name.size()), nullptr, 0);
        if (length <= 0) {
            LogWarn("[Inject] Vulkan layer target list skips a process selector that is not valid UTF-8");
            continue;
        }
        std::wstring wide(static_cast<size_t>(length), L'\0');
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(), static_cast<int>(name.size()), wide.data(),
                            length);
        wideNames.push_back(std::move(wide));
    }
    const std::wstring contents = ce::vulkan_layer_targets::SerializeTargetList(wideNames);

    std::wstring current;
    if (ce::vulkan_layer_targets::ReadPersistedTargetList(&current) && current == contents)
        return;
    const LONG status = ce::vulkan_layer_targets::WritePersistedTargetList(contents);
    if (status != ERROR_SUCCESS) {
        LogWarn("[Inject] Vulkan layer target list not written to HKCU\\%ls\\%ls (error=%ld); Vulkan titles "
                "started before CaptureEngine keep the previous list",
                ce::vulkan_layer_targets::kRegistryKey, ce::vulkan_layer_targets::kRegistryValue, status);
        return;
    }
    LogInfo("[Inject] Vulkan layer target list updated in HKCU\\%ls\\%ls (%zu selector(s))",
            ce::vulkan_layer_targets::kRegistryKey, ce::vulkan_layer_targets::kRegistryValue, wideNames.size());
}

// Removes any persisted Vulkan layer target list when no injectable targets are configured,
// matching VulkanLayerResidency(false) so trace-mode test selectors never repopulate HKCU.
static void ClearPersistedVulkanLayerTargetList() {
    std::wstring current;
    if (!ce::vulkan_layer_targets::ReadPersistedTargetList(&current))
        return;
    const LONG status = ce::vulkan_layer_targets::DeletePersistedTargetList();
    if (status != ERROR_SUCCESS) {
        LogWarn("[Inject] Failed to clear HKCU\\%ls\\%ls with zero injectable targets (error=%ld)",
                ce::vulkan_layer_targets::kRegistryKey, ce::vulkan_layer_targets::kRegistryValue, status);
        return;
    }
    LogInfo("[Inject] Cleared Vulkan layer target list in HKCU\\%ls\\%ls (no injectable targets configured)",
            ce::vulkan_layer_targets::kRegistryKey, ce::vulkan_layer_targets::kRegistryValue);
}

namespace {
ce::selector_policy::Publisher& SelectorPublisher() {
    static ce::selector_policy::Publisher publisher;
    return publisher;
}
}  // namespace

bool PopulateWhitelistCache(DiscoveryInfo* discovery, const AppConfig& config) {
    if (!discovery)
        return false;

    std::vector<std::string> persistedNames;
    auto addSelector = [&](const std::string& selector, bool allow) {
        if (selector.empty())
            return;
        const std::string encoded = ce::utf8::AsciiLowerCopy(ce::config::EncodeProcessSelector(selector, allow));
        const auto previous = std::find(persistedNames.begin(), persistedNames.end(), encoded);
        if (previous != persistedNames.end())
            persistedNames.erase(previous);
        persistedNames.push_back(encoded);
    };

    size_t gameCount = 0;
    size_t overlayCount = 0;
    for (const auto& entry : config.gameWhitelist) {
        addSelector(entry.pattern, true);
        ++gameCount;
        if (IsTraceLoggingEnabled(config.logLevel))
            LogInfo("[Inject] Added game to whitelist cache: %s", entry.pattern.c_str());
    }
    for (const auto& entry : config.overlayWhitelist) {
        addSelector(entry.pattern, true);
        ++overlayCount;
        if (IsTraceLoggingEnabled(config.logLevel))
            LogInfo("[Inject] Added overlay target to whitelist cache: %s", entry.pattern.c_str());
    }

    if (IsTraceLoggingEnabled(config.logLevel)) {
        addSelector("dx12_test.exe", true);
        addSelector("dx11_test.exe", true);
        addSelector("vulkan_test.exe", true);
    }

    // Publish every profile in source order, including positive decisions.
    // Equal-specificity profiles use the last decision in the matching policy.
    size_t denyCount = 0;
    for (const ApplicationProfile& profile : config.applicationProfiles) {
        if (!profile.target.HasProcess())
            continue;
        const bool allow = profile.injectionMode != ApplicationInjectionMode::kNone;
        addSelector(profile.target.pattern, allow);
        if (!allow)
            ++denyCount;
    }

    if (!SelectorPublisher().Publish(GetCurrentProcessId(), persistedNames, discovery->selectorPolicyGeneration,
                                     ce::session_ipc_security::SharedSecurityAttributes())) {
        LogError("[Inject] Could not publish the complete process selector policy (error=%lu); retaining prior policy",
                 GetLastError());
        return false;
    }
    if (HasInjectableTargets(config)) {
        PersistVulkanLayerTargetList(persistedNames);
    } else {
        ClearPersistedVulkanLayerTargetList();
    }
    LogInfo("[Inject] Selector policy published: games=%zu overlayTargets=%zu denySelectors=%zu total=%zu traceExtras=%d",
            gameCount, overlayCount, denyCount, persistedNames.size(), IsTraceLoggingEnabled(config.logLevel) ? 1 : 0);
    return true;
}

void ResetWhitelistCache(DiscoveryInfo* discovery) {
    if (discovery)
        SelectorPublisher().Reset(discovery->selectorPolicyGeneration);
}
