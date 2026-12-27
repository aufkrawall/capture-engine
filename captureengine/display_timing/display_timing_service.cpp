#include "display_timing_service_internal.h"

#include <utility>

using namespace display_timing_etw;

namespace {
constexpr int64_t kTimestampReorderWindowUs = 24'000;
constexpr uint64_t kHealthLogPeriodMs = 10'000;
constexpr DWORD kTraceFlushPeriodMs = 8;
// Display modes change rarely; a stale period only disables or narrows the
// refresh bound, because every bound is also limited by an observed blank.
constexpr uint64_t kRefreshPeriodQueryMs = 2'000;

}  // namespace

void DisplayTimingService::Impl::Start() {
    if (started_.exchange(true, std::memory_order_acq_rel))
        return;

    LARGE_INTEGER frequency = {};
    QueryPerformanceFrequency(&frequency);
    qpcFrequency_ = frequency.QuadPart;
    submissions_.SetMaxCompletionAge(kMaxSubmitToCompletionUs * qpcFrequency_ / 1'000'000);
    inputBursts_.SetMaximumGap(kInputRetrievalBurstGapUs * qpcFrequency_ / 1'000'000);
    nvidiaSchedule_.SetQpcFrequency(qpcFrequency_);
    outputs_.SetQpcFrequency(qpcFrequency_);
    RefreshDisplayPeriods();
    brokerConfigured_ = ce::elevation::ServiceEnabled();
    attemptedServicePid_ = ce::elevation::ServiceProcessId();
    // A service instance whose trace this process was not allowed to consume is not retried; the
    // local backend takes over until a new service instance appears.
    brokerTrace_ = brokerConfigured_ && attemptedServicePid_ != deniedServicePid_.load() &&
                   broker_.Connect(ce::elevation::ControllerPid()) && broker_.AcquireTrace();
    ULONG status = ERROR_SUCCESS;
    if (brokerTrace_) {
        wcscpy_s(sessionName_, ce::elevation::kTraceName);
        LogInfo("[DisplayTiming] Consuming the service-owned trace without controlling its session");
    } else {
        broker_.Disconnect();
        swprintf(sessionName_, std::size(sessionName_), L"CE_DisplayTiming_%08X", GetCurrentProcessId());
        status = ce::display_timing_startup::OpenSessionAndEnableProviders(&session_, sessionName_);
    }
    if (status != ERROR_SUCCESS) {
        SetStartupFailure(status);
        return;
    }

    EVENT_TRACE_LOGFILEW trace = {};
    trace.LoggerName = sessionName_;
    trace.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD |
                             PROCESS_TRACE_MODE_RAW_TIMESTAMP;
    trace.EventRecordCallback = &EventRecordThunk;
    trace.BufferCallback = &BufferThunk;
    trace.Context = this;
    traceHandle_ = OpenTraceW(&trace);
    if (traceHandle_ == INVALID_PROCESSTRACE_HANDLE && brokerTrace_) {
        const DWORD consumerError = GetLastError();
        broker_.ReleaseTrace();
        broker_.Disconnect();
        brokerTrace_ = false;
        LogWarn("[DisplayTiming] Service trace could not be consumed (error=%lu); trying the local backend",
                consumerError);
        swprintf(sessionName_, std::size(sessionName_), L"CE_DisplayTiming_%08X", GetCurrentProcessId());
        const ULONG localStatus = ce::display_timing_startup::OpenSessionAndEnableProviders(&session_, sessionName_);
        if (localStatus != ERROR_SUCCESS) {
            SetStartupFailure(localStatus);
            return;
        }
        traceHandle_ = OpenTraceW(&trace);
    }
    if (traceHandle_ == INVALID_PROCESSTRACE_HANDLE) {
        SetStartupFailure(GetLastError());
        StopTraceSession();
        return;
    }

    if (brokerTrace_)
        StartStallTrace();
    else if (Log_IsEnabled(LogLevel::Trace))
        LogInfo("[DisplayStallTrace] no raw display traces for stall episodes: this display trace is CE's own, and the "
                "recorder runs in the elevation service");

    stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stopEvent_) {
        SetStartupFailure(GetLastError());
        CloseTrace(traceHandle_);
        traceHandle_ = INVALID_PROCESSTRACE_HANDLE;
        StopTraceSession();
        return;
    }

    auto activeProperties = MakeProperties(sessionName_);
    const ULONG queryStatus = ControlTraceW(0, sessionName_, activeProperties.Get(), EVENT_TRACE_CONTROL_QUERY);
    const bool independent = queryStatus == ERROR_SUCCESS &&
        (activeProperties.Get()->LogFileMode & EVENT_TRACE_INDEPENDENT_SESSION_MODE) != 0;
    kernelMsFlush_ = queryStatus == ERROR_SUCCESS &&
        HasKernelMillisecondFlushTimer(activeProperties.Get()->LogFileMode, activeProperties.Get()->FlushTimer);
    startupStatus_.store(DisplayTimingStatus::Starting, std::memory_order_release);
    consuming_.store(true, std::memory_order_release);
    processThread_ = std::thread([this] {
        const ULONG traceStatus = ProcessTrace(&traceHandle_, 1, nullptr, nullptr);
        // ERROR_CANCELLED is the ordinary result of stopping the session.
        if (traceStatus != ERROR_SUCCESS && traceStatus != ERROR_CANCELLED) {
            startupStatus_.store(DisplayTimingStatus::Failed, std::memory_order_release);
            if (brokerTrace_)
                deniedServicePid_.store(attemptedServicePid_);
            LogWarn("[DisplayTiming] Event consumption stopped: %lu%s", traceStatus,
                    brokerTrace_ ? " (service trace; using the local backend until the service restarts)" : "");
        }
        consuming_.store(false, std::memory_order_release);
    });
    flushThread_ = std::thread([this] { FlushLoop(); });
    LogInfo("[DisplayTiming] Screen-change timing service started (flush=%lums flushMode=%s reorder=%lldus "
            "timestampPolicy=event/no-grid graphTime=refresh-bounded isolation=%s traceQuery=%lu)",
            kTraceFlushPeriodMs, brokerTrace_ ? "broker" : (kernelMsFlush_ ? "kernel" : "user"),
            static_cast<long long>(kTimestampReorderWindowUs),
            queryStatus == ERROR_SUCCESS ? (independent ? "independent" : "shared-writer-failures") : "unknown",
            queryStatus);
}

void DisplayTimingService::Impl::UpdateTargets(const std::vector<DisplayTimingTarget>& requested) {
    std::vector<DisplayTimingTarget> targets = requested;
    const uint64_t nowMs = GetTickCount64();
    std::optional<display_timing_presenters::Window> window;
    if (consuming_.load(std::memory_order_acquire)) {
        std::lock_guard<std::mutex> lock(mutex_);
        window = presenters_.TakeWindow(nowMs);
    }
    // Outside the lock: it may read the process list, and the trace callback must not wait for that.
    rendererSearch_.Resolve(targets, window, nowMs);
    std::vector<SharedDisplayTiming*> reportOutputs;
    std::vector<uint64_t> reports;
    if (window) {
        std::vector<uint32_t> renderers;
        for (const auto& target : targets) {
            const uint32_t renderer = target.output ? rendererSearch_.FoundFor(target.sourcePid) : 0;
            if (renderer != 0) {
                reportOutputs.push_back(target.output);
                renderers.push_back(renderer);
            }
        }
        reports = rendererReports_.Describe(renderers, *window);
    }

    std::lock_guard<std::mutex> lock(mutex_);

    for (const auto& oldTarget : targets_) {
        const bool retained = std::any_of(targets.begin(), targets.end(), [&](const DisplayTimingTarget& target) {
            return target.output == oldTarget.output && target.sourcePid == oldTarget.sourcePid &&
                   target.rendererPid == oldTarget.rendererPid;
        });
        if (!retained && oldTarget.output) {
            oldTarget.output->Reset(0, 0, DisplayTimingStatus::Unavailable);
            outputs_.Forget(oldTarget.output);
        }
    }

    for (const auto& target : targets) {
        const bool unchanged = std::any_of(targets_.begin(), targets_.end(), [&](const DisplayTimingTarget& old) {
            return target.output == old.output && target.sourcePid == old.sourcePid &&
                   target.rendererPid == old.rendererPid;
        });
        if (!unchanged && target.output) {
            target.output->Reset(target.sourcePid, target.rendererPid,
                                 startupStatus_.load(std::memory_order_acquire));
            outputs_.Track(target.output);
        }
    }
    for (std::size_t i = 0; i < reports.size(); ++i)
        reportOutputs[i]->rendererOutput.store(reports[i], std::memory_order_release);
    targets_ = std::move(targets);
}

ULONG WINAPI DisplayTimingService::Impl::BufferThunk(EVENT_TRACE_LOGFILEW* trace) {
    auto* self = static_cast<Impl*>(trace->Context);
    self->ObserveTraceLosses(trace->EventsLost);
    LARGE_INTEGER now = {};
    QueryPerformanceCounter(&now);
    self->DrainReady(now.QuadPart, false);
    return TRUE;
}

void DisplayTimingService::Impl::SetStartupFailure(ULONG error) {
    const DisplayTimingStatus status =
        error == ERROR_ACCESS_DENIED ? DisplayTimingStatus::AccessDenied : DisplayTimingStatus::Failed;
    startupStatus_.store(status, std::memory_order_release);
    ce::display_timing_startup::LogStartupFailure(error);
    broker_.ReleaseTrace();
    broker_.Disconnect();
    brokerTrace_ = false;
}

void DisplayTimingService::Impl::ObserveTraceLosses(ULONG eventsLost) {
    ULONG loggedTotal = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (eventsLost > observedTraceEventsLost_) {
            const ULONG newlyLost = eventsLost - observedTraceEventsLost_;
            observedTraceEventsLost_ = eventsLost;
            for (const auto& target : targets_) {
                if (target.output)
                    target.output->droppedTimestampCount.fetch_add(newlyLost, std::memory_order_relaxed);
            }
        }
        const uint64_t now = GetTickCount64();
        if (observedTraceEventsLost_ > loggedTraceEventsLost_ &&
            (lastTraceLossLogTime_ == 0 || now - lastTraceLossLogTime_ >= 10000)) {
            loggedTraceEventsLost_ = observedTraceEventsLost_;
            lastTraceLossLogTime_ = now;
            loggedTotal = loggedTraceEventsLost_;
        }
    }
    if (loggedTotal != 0)
        LogWarn("[DisplayTiming] Graphics event loss detected: total=%lu", loggedTotal);
}

void DisplayTimingService::Impl::SortPending() noexcept {
    std::sort(pendingTimestamps_.begin(), pendingTimestamps_.end(), [](const auto& a, const auto& b) {
        return a.timestamp != b.timestamp ? a.timestamp < b.timestamp : a.arrivalOrder < b.arrivalOrder;
    });
}

void DisplayTimingService::Impl::DrainReady(int64_t nowQpc, bool force) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (lastPruneQpc_ == 0 || nowQpc - lastPruneQpc_ >= qpcFrequency_ * 5) {
        PruneAssociations(nowQpc - qpcFrequency_ * 10);
        lastPruneQpc_ = nowQpc;
    }
    if (nowQpc - lastSubmissionPruneQpc_ >= qpcFrequency_ / 4)
        PruneSubmissions(nowQpc);
    if (pendingTimestamps_.empty())
        return;
    SortPending();
    const int64_t cutoff = nowQpc - (kTimestampReorderWindowUs * qpcFrequency_) / 1'000'000;
    const int64_t publishUs = DisplayTimingQpcToUs(nowQpc, qpcFrequency_);
    std::size_t consumed = 0;
    for (auto& pending : pendingTimestamps_) {
        if (!force && pending.timestamp > cutoff)
            break;
        if (ShouldPublish(pending)) {
            PublishPending(pending, publishUs);
            if (pending.completionKind != DisplayCompletionKind::Unconditional) {
                ++fallbackPublished_;
                correlation_.CommitFallback(pending);
            }
        } else {
            ++suppressedTimestamps_;
            if (pending.completionKind != DisplayCompletionKind::Unconditional)
                ++fallbackSuppressed_;
        }
        ++consumed;
    }
    pendingTimestamps_.erase(
        pendingTimestamps_.begin(),
        pendingTimestamps_.begin() + static_cast<std::vector<PendingTimestamp>::difference_type>(consumed));
}

void DisplayTimingService::Impl::DrainReadyNoexcept(int64_t nowQpc) noexcept {
    if (pendingTimestamps_.empty())
        return;
    SortPending();
    const int64_t publishUs = DisplayTimingQpcToUs(nowQpc, qpcFrequency_);
    for (const auto& pending : pendingTimestamps_)
        if (ShouldPublish(pending))
            PublishPending(pending, publishUs);
    pendingTimestamps_.clear();
}

void DisplayTimingService::Impl::PruneSubmissions(int64_t nowQpc) {
    const int64_t boundQpc =
        (kMaxSubmitToCompletionUs + kTimestampReorderWindowUs) * qpcFrequency_ / 1'000'000;
    const uint64_t expired = submissions_.PruneBefore(nowQpc - boundQpc);
    composed_.PruneBefore(nowQpc - boundQpc);
    lastSubmissionPruneQpc_ = nowQpc;
    // Only the tracked processes' own flips end the composed state, and only
    // once the compositor's flips no longer show them.
    const auto transition = expiryMonitor_.Observe(expired, ownCompletions_, composed_.claimed(), GetTickCount64());
    // What the compositor and the composition tokens did during the episode, read before End forgets the compositor.
    DisplayExpiryEpisodeActivity activity;
    activity.compositorPid = composed_.compositorPid();
    activity.compositorPresents = composed_.compositorPresents();
    activity.compositorFlips = composed_.compositorFlips();
    activity.tokens = tokens_.episode();
    if (transition == DisplaySubmissionExpiryMonitor::Transition::Started) {
        const uint32_t processId = submissions_.lastExpiredProcessId();
        composed_.Begin(processId, FindCompositorProcessId(processId));
        tokens_.BeginEpisode();
    } else if (transition == DisplaySubmissionExpiryMonitor::Transition::Stopped) {
        submissions_.EraseProcess(composed_.compositorPid());
        composed_.End();
    }
    LogSubmissionExpiryTransition(transition, submissions_.lastExpiredProcessId(), composed_.compositorPid(),
                                  expired, expiryMonitor_.lastCompleted(), expiryMonitor_.lastComposedClaimed(),
                                  expiryMonitor_.refusedStops(), expiryMonitor_.episodeDurationMs(), activity);
    if (stallTraceActive_) {
        DWORD foregroundProcessId = 0;
        if (const HWND foreground = GetForegroundWindow())
            GetWindowThreadProcessId(foreground, &foregroundProcessId);
        stallTraceSealer_.Request(
            stallTracePolicy_.Observe(DisplayTimingQpcToUs(nowQpc, qpcFrequency_), foregroundProcessId));
    }
}

// Only with [Diagnostics] display_stall_trace and trace logging: the recording enables DxgKrnl, DWM and DXGI events
// machine-wide while a game is tracked, a diagnostic cost, and each sealed file takes up to 256 MB beside sensors.log.
void DisplayTimingService::Impl::StartStallTrace() {
    const std::string folder = Log_GetDirectory();
    if (!Log_IsEnabled(LogLevel::Trace) || folder.empty())
        return;
    if (!recordDisplayStalls_) {
        LogInfo("[DisplayStallTrace] off: no raw display traces for stall episodes ([Diagnostics] display_stall_trace=true "
                "records them, read when Capture Engine starts)");
        return;
    }
    DWORD status = ERROR_SUCCESS;
    {
        std::lock_guard<std::mutex> lock(brokerMutex_);
        status = broker_.StartDisplayFlightTrace();
    }
    if (status != ERROR_SUCCESS) {
        LogInfo("[DisplayStallTrace] no raw display traces for stall episodes (status=%lu%s)", status,
                status == ERROR_NOT_SUPPORTED ? ": the elevation service predates them" : "");
        return;
    }
    // Log_Init's path is in the Windows code page (role_host.cpp).
    const int wideLength = MultiByteToWideChar(CP_ACP, 0, folder.c_str(), static_cast<int>(folder.size()), nullptr, 0);
    std::wstring wideFolder(wideLength > 0 ? static_cast<size_t>(wideLength) : 0, L'\0');
    if (wideLength > 0)
        MultiByteToWideChar(CP_ACP, 0, folder.c_str(), static_cast<int>(folder.size()), wideFolder.data(), wideLength);
    stallTraceSealer_.Start(
        [this](ce::elevation::SealedDisplayTrace& sealed) {
            std::lock_guard<std::mutex> lock(brokerMutex_);
            return broker_.SealDisplayFlightTrace(sealed);
        },
        std::move(wideFolder));
    stallTraceActive_ = true;
    LogInfo("[DisplayStallTrace] recording the display pipeline in the elevation service; when the foreground game "
            "keeps presenting and the screen does not change for %lldms or more (from its first unshown present), the "
            "recording is sealed into this folder when the screen changes again, and once at %lldms while it lasts "
            "(at most %u per session); a swapchain switch whose first frame shows sooner is sealed as a reference "
            "(reason=switch, at most %u per session)",
            static_cast<long long>(display_stall_trace::kMinimumSilenceUs / 1000),
            static_cast<long long>(display_stall_trace::kOngoingSealUs / 1000),
            display_stall_trace::kMaximumSealsPerSession, display_stall_trace::kMaximumSwitchSealsPerSession);
}

void DisplayTimingService::Impl::PruneAssociations(int64_t cutoff) {
    correlation_.Prune(cutoff);
    nvidiaSchedule_.PruneBefore(cutoff);
}

bool DisplayTimingService::Impl::IsScreenTime(const PendingTimestamp& pending) {
    return pending.screenTimeResolved;
}

void DisplayTimingService::Impl::PublishPending(const PendingTimestamp& pending, int64_t publishUs) {
    DisplayTimingPublication sample;
    sample.processId = pending.processId;
    sample.timestampQpc = pending.timestamp;
    sample.presentStartQpc = pending.presentStartTimestamp;
    sample.screenTimeResolved = IsScreenTime(pending);
    sample.synchronizedFlip =
        pending.completionKind == DisplayCompletionKind::Sync && pending.synchronizedFlip;
    sample.displaySource = pending.displaySource;
    sample.composed = pending.composed;
    sample.milestones = pending.milestones;
    if (stallTraceActive_)
        stallTracePolicy_.OnScreenChange(pending.processId, DisplayTimingQpcToUs(pending.timestamp, qpcFrequency_));
    outputs_.Publish(
        targets_, sample, publishUs, composed_.confirmedProcessId(),
        [this](uint32_t source) { return refreshPeriods_.PeriodUs(source); },
        [this](uint32_t source, int64_t from, int64_t until) {
            return verticalBlanks_.FirstBlankInRange(source, from, until);
        });
}

void DisplayTimingService::Impl::RefreshDisplayPeriods() {
    const DisplayRefreshPeriods periods = QueryDisplayRefreshPeriods();
    std::lock_guard<std::mutex> lock(mutex_);
    lastRefreshQueryTime_ = GetTickCount64();
    if (refreshPeriodsLogged_ && periods == refreshPeriods_)
        return;
    refreshPeriods_ = periods;
    refreshPeriodsLogged_ = true;
    LogDisplayRefreshPeriods(periods);
}

bool DisplayTimingService::Impl::SnapshotHealth(DisplayTimingHealth& health) {
    std::lock_guard<std::mutex> lock(mutex_);
    const uint64_t now = GetTickCount64();
    if (targets_.empty() || (lastHealthLogTime_ != 0 && now - lastHealthLogTime_ < kHealthLogPeriodMs))
        return false;
    const bool firstWindow = lastHealthLogTime_ == 0;
    lastHealthLogTime_ = now;
    if (firstWindow)
        return false;
    health.presents = submissions_.observedPresents();
    health.ignoredTestPresents = submissions_.ignoredTestPresents();
    health.associations = submissions_.observedAssociations();
    health.expiredAssociations = submissions_.expiredAssociations();
    health.staleCompletions = submissions_.rejectedStaleCompletions();
    health.milestoneReady = submissions_.readyMarks();
    health.milestoneProgrammed = submissions_.programmedMarks();
    health.submissionsExpiring = expiryMonitor_.expiring();
    health.queued = queuedTimestamps_;
    health.published = outputs_.published();
    health.suppressed = suppressedTimestamps_;
    health.regressed = outputs_.regressed();
    health.payloadReceived = frameTypePayloadReceived_;
    health.payloadValid = frameTypePayloadValid_;
    health.payloadCorrelated = frameTypeCorrelated_;
    health.payloadPending = correlation_.pendingPayloads().size();
    health.payloadPendingObserved = frameTypePendingObserved_;
    health.authoritative = frameTypeAuthoritative_;
    health.payloadDuplicate = frameTypePayloadDuplicate_;
    health.payloadLate = frameTypePayloadLate_;
    health.fallbackPublished = fallbackPublished_;
    health.fallbackSuppressed = fallbackSuppressed_;
    health.inputRetrievals = inputBursts_.observed();
    health.inputBursts = inputBursts_.emitted();
    SetNvidiaFlipSchedule(health, nvidiaSchedule_, qpcFrequency_);
    SetComposedPresentation(health, composed_);
    health.compositorPresents = composed_.compositorPresents();
    health.compositorFlips = composed_.compositorFlips();
    health.tokensCreated = tokens_.created();
    health.tokensUnmatched = tokens_.unmatched();
    health.tokensUndecodable = tokensUndecodable_;
    health.vrrSyncOverrides = vrrOverrides_.overrides();
    health.tokens = tokens_.total();
    health.surfaceOnsetsLogged = surfaceOnsetLines_;
    health.surfaceOnsetsUnlogged = surfaceOnsetsUnlogged_;
    health.surfaceOnsetsDropped = tokens_.onsetsDropped();
    health.completions = completionsBySource_;
    const uint32_t blankSource = verticalBlanks_.busiestSource();
    health.blankIntervalUs = DisplayTimingQpcToUs(verticalBlanks_.PeriodUs(blankSource), qpcFrequency_);
    health.blanksObserved = verticalBlanks_.observedBlanks(blankSource);
    health.blankClockPeriodic = verticalBlanks_.HasPeriodicCadence(blankSource);
    SetBlankIntervals(health, blankIntervals_);
    SetLatchIntervals(health, latchIntervals_);
    SnapshotIntervals(health);
    return true;
}

void DisplayTimingService::Impl::SnapshotIntervals(DisplayTimingHealth& health) {
    outputs_.Snapshot(health);
    SetRuntimeIntervals(health, runtimeIntervals_);
    runtimeIntervals_.StartWindow();
    blankIntervals_.StartWindow();
    latchIntervals_.StartWindow();
}

void DisplayTimingService::Impl::LogHealthIfDue() {
    DisplayTimingHealth health;
    if (SnapshotHealth(health))
        LogDisplayTimingHealth(health);
}

void DisplayTimingService::Impl::FlushLoop() {
    while (WaitForSingleObject(stopEvent_, kTraceFlushPeriodMs) == WAIT_TIMEOUT) {
        if (!brokerTrace_ && !kernelMsFlush_) {
            auto flushProperties = MakeProperties(sessionName_);
            FlushTraceW(session_, sessionName_, flushProperties.Get());
        }
        LARGE_INTEGER now = {};
        QueryPerformanceCounter(&now);
        DrainReady(now.QuadPart, false);
        LogHealthIfDue();
        if (GetTickCount64() - lastRefreshQueryTime_ >= kRefreshPeriodQueryMs)
            RefreshDisplayPeriods();
    }
}

void DisplayTimingService::Impl::StopTraceSession() {
    if (session_ != 0) {
        auto stopProperties = MakeProperties(sessionName_);
        ControlTraceW(session_, sessionName_, stopProperties.Get(), EVENT_TRACE_CONTROL_STOP);
        session_ = 0;
    }
}

void DisplayTimingService::Impl::StopNoexcept() noexcept {
    // Before broker_ is released: the sealer's thread uses it.
    stallTraceSealer_.Stop();
    stallTraceActive_ = false;
    if (stopEvent_)
        SetEvent(stopEvent_);
    if (flushThread_.joinable())
        flushThread_.join();
    StopTraceSession();
    if (brokerTrace_ && traceHandle_ != INVALID_PROCESSTRACE_HANDLE) {
        CloseTrace(traceHandle_);
    }
    if (processThread_.joinable())
        processThread_.join();
    if (traceHandle_ != INVALID_PROCESSTRACE_HANDLE) {
        if (!brokerTrace_) CloseTrace(traceHandle_);
        traceHandle_ = INVALID_PROCESSTRACE_HANDLE;
    }
    broker_.ReleaseTrace();
    broker_.Disconnect();
    LARGE_INTEGER now = {};
    QueryPerformanceCounter(&now);
    DrainReadyNoexcept(now.QuadPart);
    if (stopEvent_) {
        CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
    }
    correlation_.Clear();
    nvidiaSchedule_.Clear();
    composed_.End();
    verticalBlanks_.Clear();
    submissions_.Clear();
}

DisplayTimingService::DisplayTimingService(bool recordDisplayStalls)
    : impl_(std::make_unique<Impl>(recordDisplayStalls)) {}

DisplayTimingService::~DisplayTimingService() = default;

void DisplayTimingService::Start() {
    impl_->Start();
}

void DisplayTimingService::UpdateTargets(const std::vector<DisplayTimingTarget>& targets) {
    impl_->UpdateTargets(targets);
}

bool DisplayTimingService::Impl::NeedsRestart() const {
    const bool configured = ce::elevation::ServiceEnabled();
    if (configured != brokerConfigured_) return true;
    bool brokerConnected = false;
    {
        std::lock_guard<std::mutex> lock(brokerMutex_);
        brokerConnected = broker_.Connected();
    }
    if (brokerTrace_ && (!brokerConnected || !consuming_.load(std::memory_order_acquire))) return true;
    const uint32_t pid = configured ? ce::elevation::ServiceProcessId() : 0;
    return configured && !brokerTrace_ && pid != 0 && pid != attemptedServicePid_;
}

bool DisplayTimingService::NeedsRestart() const { return impl_->NeedsRestart(); }
