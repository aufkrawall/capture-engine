#include "media_main_internal.h"
#include "media_main_encoder_session.h"

#include <cmath>
#include <cstdio>
#include <vector>

// Inject CFR start: frame zero by content target, and the encoder prewarm that keeps the first encode
// from holding it. Evidence and rationale: llm-wiki/cfr-capture-sync.md ("Inject frame zero").

bool MediaEncoderSession::SelectInjectCfrStartFrame() {
    // The go-live iteration's selector still ran the warm-up rule and popped the oldest buffered frame;
    // it competes with the rest here.
    if (popped && frame.isInjectMode) {
        bufferedInjectFrames.push_front(std::move(frame));
        frame = QueuedFrame{};
        popped = false;
    }

    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (injectStartWaitStartQpc <= 0) {
        injectStartWaitStartQpc = now.QuadPart;
    }
    const size_t requiredReserve =
        ce::capture_policy::GetInjectReserveFrames(false, smoothedInjectFenceMs, frameIntervalMs);
    size_t protectedTail = ce::capture_policy::GetMinBufferedInjectFrames(requiredReserve, false);
    auto queryCopyCompletion = [&](size_t index) {
        using ce::capture_policy::InjectFrameCopyCompletion;
        const QueuedFrame& candidate = bufferedInjectFrames[index];
        injectCopyLagTracker.ObserveFrameLead(candidate.timestamp, candidate.enqueueQpc, false);
        if (candidate.isShmem) {
            return InjectFrameCopyCompletion::kComplete;
        }
        if (!ce::mediaengine_api::MediaEngine_QueryInjectFrameCopyCompletion) {
            return InjectFrameCopyCompletion::kUnknown;
        }
        const int32_t completion = ce::mediaengine_api::MediaEngine_QueryInjectFrameCopyCompletion(
            MediaState().engine, reinterpret_cast<uint64_t>(candidate.fenceHandle), candidate.fenceValue,
            candidate.sourcePid, candidate.transportGeneration);
        if (completion > 0) {
            return InjectFrameCopyCompletion::kComplete;
        }
        if (completion == 0) {
            injectCopyLagTracker.ObservePendingFrame(now.QuadPart, candidate.timestamp, candidate.enqueueQpc, false);
            return InjectFrameCopyCompletion::kPending;
        }
        return InjectFrameCopyCompletion::kUnknown;
    };
    protectedTail = ce::capture_policy::ExtendInjectTailOverPendingCopies(bufferedInjectFrames.size(), protectedTail,
                                                                          queryCopyCompletion);
    protectedTail = ce::capture_policy::ReleaseSettledInjectTailFrames(bufferedInjectFrames.size(), protectedTail,
                                                                       queryCopyCompletion);
    refreshInjectCopyPipelineDelayForStart(/*logLock=*/false);
    const size_t eligible =
        bufferedInjectFrames.size() > protectedTail ? bufferedInjectFrames.size() - protectedTail : 0;
    std::vector<int64_t> timestamps;
    timestamps.reserve(eligible);
    for (size_t i = 0; i < eligible; ++i) {
        timestamps.push_back(bufferedInjectFrames[i].timestamp);
    }
    // The first live tick is anchored at the end of frame zero's encode (prewarmed: a few ms), so frame
    // zero's content belongs one effective content delay before now.
    const int64_t targetQpc = now.QuadPart - getInjectEffectiveContentDelayQpc();
    const int64_t sourceIntervalQpc =
        injectInputPredictor.IsCalibrated()
            ? std::max<int64_t>(1, static_cast<int64_t>(std::llround(injectInputPredictor.SmoothedIntervalQpc())))
            : targetIntervalTicks;
    const int64_t waitBudgetQpc =
        static_cast<int64_t>(ce::capture_policy::kInjectCfrStartFreshWaitMaxMs) * qpcFreq.QuadPart / 1000;
    const bool waitBudgetSpent = now.QuadPart - injectStartWaitStartQpc >= waitBudgetQpc;
    const auto decision = ce::capture_policy::DecideInjectCfrStartFrame(
        timestamps.data(), timestamps.size(), targetQpc,
        ce::capture_policy::GetInjectCfrSelectionLeadToleranceQpc(targetIntervalTicks),
        std::max<int64_t>(targetIntervalTicks, sourceIntervalQpc), waitBudgetSpent);

    for (size_t i = 0; i < decision.discardBefore && !bufferedInjectFrames.empty(); ++i) {
        QueuedFrame stale = std::move(bufferedInjectFrames.front());
        bufferedInjectFrames.pop_front();
        DiscardQueuedFrame(stale);
        ++injectStartStaleDiscards;
    }
    if (!decision.ready) {
        ++injectStartWaitTicks;
        if (injectStartWaitTicks <= 4 || (injectStartWaitTicks % 30) == 0) {
            LogInfo(
                "[EncoderThread] Inject CFR start waiting for a frame near the content target: "
                "candidateAgeUs=%lld hasCandidate=%d buffered=%zu tail=%zu discardedStale=%llu waitTicks=%u "
                "pipelineDelayUs=%lld",
                static_cast<long long>(qpcToUs(decision.ageQpc)), decision.hasCandidate ? 1 : 0,
                bufferedInjectFrames.size(), protectedTail,
                static_cast<unsigned long long>(injectStartStaleDiscards), injectStartWaitTicks,
                static_cast<long long>(qpcToUs(injectCopyPipelineDelayQpc)));
        }
        return false;
    }

    refreshInjectCopyPipelineDelayForStart(/*logLock=*/true);
    frame = std::move(bufferedInjectFrames.front());
    bufferedInjectFrames.pop_front();
    popped = true;
    injectStartSelectionQpc = now.QuadPart;
    LogInfo(
        "[EncoderThread] Inject CFR start frame: ageUs=%lld fresh=%d budgetSpent=%d discardedStale=%llu "
        "waitedMs=%lld waitTicks=%u buffered=%zu tail=%zu frame=%u ts=%lld targetQpc=%lld pipelineDelayUs=%lld",
        static_cast<long long>(qpcToUs(decision.ageQpc)), decision.fresh ? 1 : 0, waitBudgetSpent ? 1 : 0,
        static_cast<unsigned long long>(injectStartStaleDiscards),
        static_cast<long long>(qpcToUs(now.QuadPart - injectStartWaitStartQpc) / 1000), injectStartWaitTicks,
        bufferedInjectFrames.size(), protectedTail, frame.frameIndex, static_cast<long long>(frame.timestamp),
        static_cast<long long>(targetQpc), static_cast<long long>(qpcToUs(injectCopyPipelineDelayQpc)));
    injectStartWaitStartQpc = 0;
    injectStartWaitTicks = 0;
    return true;
}

void MediaEncoderSession::PrewarmInjectEncoder(const QueuedFrame& warmupFrame) {
    if (injectEncoderPrewarmDone || useScreenGrab || !warmupFrame.isInjectMode || warmupFrame.width == 0 ||
        warmupFrame.height == 0) {
        return;
    }
    if (!ce::mediaengine_api::MediaEngine_PrepareInjectVideo) {
        injectEncoderPrewarmDone = true;
        LogWarn("[EncoderThread] Inject transactional video prewarm unavailable; the first encode opens the output");
        return;
    }
    // Output, header and conversion shaders cost the first encode ~120 ms at 4K (20261019_173119), and the
    // live timeline starts where that encode ends. Paying it during the hidden warm-up keeps frame zero's
    // neighbour one tick away instead of a whole encode.
    LARGE_INTEGER startQpc;
    LARGE_INTEGER endQpc;
    QueryPerformanceCounter(&startQpc);
    const auto preparation = ce::media::submission::PrepareInject(warmupFrame);
    QueryPerformanceCounter(&endQpc);
    if (preparation == ce::media::InjectVideoPreparation::AwaitingFrame) {
        // Its texture or fence is of no use (yet). The next frame decides about the output's size and colours; without
        // one the first encode opens it.
        if (injectEncoderPrewarmUnreadable++ == 0) {
            LogInfo("[EncoderThread] Inject prewarm: encoder ready in %lldus, output waits for a readable frame "
                    "(frame=%u pid=%u dimensions=%ux%u format=%u hdr=%d)",
                    static_cast<long long>(qpcToUs(endQpc.QuadPart - startQpc.QuadPart)), warmupFrame.frameIndex,
                    warmupFrame.sourcePid, warmupFrame.width, warmupFrame.height, warmupFrame.format,
                    warmupFrame.isHDR ? 1 : 0);
        }
        return;
    }
    injectEncoderPrewarmDone = true;
    const bool prepared = preparation == ce::media::InjectVideoPreparation::Prepared;
    char line[384];
    snprintf(line, sizeof(line),
             "[EncoderThread] Inject transactional video prewarm %s: elapsed=%lldus dimensions=%ux%u format=%u "
             "hdr=%d buffered=%zu queued=%zu unreadableFrames=%u; timeline remains uncommitted%s",
             prepared ? "complete" : "FAILED", static_cast<long long>(qpcToUs(endQpc.QuadPart - startQpc.QuadPart)),
             warmupFrame.width, warmupFrame.height, warmupFrame.format, warmupFrame.isHDR ? 1 : 0,
             bufferedInjectFrames.size(), MediaState().frameQueue.Size(), injectEncoderPrewarmUnreadable,
             prepared ? "" : " (the first encode retries and reports through the normal path)");
    if (prepared) {
        LogInfo("%s", line);
    } else {
        LogWarn("%s", line);
    }
}
