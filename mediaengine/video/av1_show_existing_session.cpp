#include "av1_show_existing_session.h"

#include <windows.h>

#include <algorithm>
#include <climits>
#include <cstring>
#include <iterator>
#include <string>

#include "mediaengine/engine/mediaengine.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/dict.h>
#include <libavutil/opt.h>
}

namespace ce::media {
namespace {

constexpr uint64_t kWindowLogIntervalMs = 10000;
// Committed show-existing slots may wait this long behind unreturned NVENC
// packets in a file recording. FFmpeg returns a packet only once `delay`
// newer frames were sent, so with sparse fresh frames (static scenes, slow
// sources) a pipeline-sized bound re-encoded most repeats (measured: one in
// ten unique, ~60% still encoded). The audio pull subtracts pending slots via
// GetEncoderInFlightFrames. A live stream keeps the pipeline-sized bound: its
// packets never wait longer than one more encoder pipeline.
constexpr int kFilePendingLatencyBudgetMs = 1000;

// User custom options that cannot change references, keyframes or frame
// types. Anything else (nonref_p, intra refresh, lookahead, GOP, B-frames, ...)
// keeps the session on re-encoded repeats.
bool IsReferenceNeutralCustomOption(const std::string& key) {
    static const char* const kAllowed[] = {
        "preset",        "tune",       "level",       "tier",
        "profile",       "rc",         "b",           "maxrate",
        "bufsize",       "cq",         "qp",          "multipass",
        "spatial-aq",    "surfaces",   "aq-strength", "split_encode_mode",
        "init_qpP",      "delay",      "gpu",         "highbitdepth",
        "weighted_pred", "s12m_tc",    "qmin",        "qmax",
        "init_qpB",      "init_qpI",
    };
    return std::any_of(std::begin(kAllowed), std::end(kAllowed), [&](const char* allowed) { return key == allowed; });
}

int64_t ReadNvencInt(AVCodecContext* context, const char* name, int64_t fallback) {
    int64_t value = fallback;
    if (!context || !context->priv_data || av_opt_get_int(context->priv_data, name, 0, &value) < 0)
        return fallback;
    return value;
}

std::string ReencodeBreakdown(const Av1ShowExistingStats& now, const Av1ShowExistingStats& start) {
    std::string out;
    for (size_t reason = 0; reason < static_cast<size_t>(Av1RepeatReencodeReason::Count); ++reason) {
        const uint64_t count = now.reencoded[reason] - start.reencoded[reason];
        if (count == 0)
            continue;
        if (!out.empty())
            out += ',';
        out += Av1RepeatReencodeReasonName(static_cast<Av1RepeatReencodeReason>(reason));
        out += '=';
        out += std::to_string(count);
    }
    return out.empty() ? "none" : out;
}

}  // namespace

const char* Av1ShowExistingIneligibleReason(const Av1ShowExistingInputs& inputs, const AVCodec* codec) {
    if (inputs.encoder != "av1_nvenc")
        return "codec";
    if (inputs.vfr)
        return "vfr";
    if (inputs.fps <= 0 || inputs.keyframeIntervalSeconds <= 0)
        return "keyframe_interval_default";
    if (inputs.maxBFrames > 0)
        return "b_frames";
    if (inputs.lookaheadActive)
        return "lookahead_scene_cut_keyframes";
    for (const auto& key : inputs.customOptionKeys) {
        if (!IsReferenceNeutralCustomOption(key))
            return "custom_option";
    }
    if (!codec || !codec->priv_class ||
        !av_opt_find(static_cast<void*>(const_cast<AVClass**>(&codec->priv_class)), "idr_free_bitrate_change", nullptr,
                     0, AV_OPT_SEARCH_FAKE_OBJ))
        return "ffmpeg_without_idr_free_bitrate_change";
    return nullptr;
}

Av1ShowExistingSession::~Av1ShowExistingSession() {
    av_packet_free(&unitPacket_);
}

void Av1ShowExistingSession::Configure(const Av1ShowExistingInputs& inputs, const AVCodec* codec,
                                       AVDictionary** options) {
    Stop();
    fps_ = inputs.fps;
    live_ = inputs.liveOutput;
    // A live stream has its own cap; an `rc` of the user's own is not ours to steer.
    reserveWanted_ = inputs.variableBitrate && !inputs.liveOutput &&
                     std::find(inputs.customOptionKeys.begin(), inputs.customOptionKeys.end(), "rc") ==
                         inputs.customOptionKeys.end();
    encoderLookahead_ = inputs.lookaheadActive;
    ineligibleReason_ = Av1ShowExistingIneligibleReason(inputs, codec);
    eligible_ = ineligibleReason_ == nullptr;
    if (!eligible_)
        return;
    av_dict_set(options, "forced-idr", "1", 0);
    av_dict_set(options, "idr_free_bitrate_change", "1", 0);
}

void Av1ShowExistingSession::Start(AVCodecContext* context, uint32_t pipelineDepth) {
    pipelineDepth_ = std::max<uint32_t>(1, pipelineDepth);
    Av1ShowExistingConfig config;
    config.armAfterInterFrames = pipelineDepth_;
    config.maxPendingShowExisting =
        live_ ? pipelineDepth_
              : std::max<uint32_t>(pipelineDepth_,
                                   static_cast<uint32_t>(std::max(0, fps_) * kFilePendingLatencyBudgetMs / 1000));
    config.enabled = eligible_;
    config.disabledReason = ineligibleReason_ ? ineligibleReason_ : "";
    gop_ = context->gop_size;
    if (config.enabled && (gop_ < 2 || gop_ > INT_MAX / 4)) {
        config.enabled = false;
        config.disabledReason = "gop_unknown";
    }
    capSlots_ = 2 * gop_;
    encodedAfterKey_ = 0;
    slotsAfterKey_ = 0;
    anySubmit_ = false;
    const bool needsCompensation = context->bit_rate > 0 || context->rc_max_rate > 0;
    const int64_t dynamicBitrate = ReadNvencInt(context, "dyn_bitrate_supported", 0);
    if (config.enabled && needsCompensation && dynamicBitrate != 1) {
        config.enabled = false;
        config.disabledReason = "no_dynamic_bitrate";
    }
    // NV_ENC_PARAMS_RC_CONSTQP (nvEncodeAPI.h). FFmpeg skips bitrate reconfiguration entirely in constant QP
    // (reconfig_encoder in nvenc.c), and the option holds the effective mode once open derived it (a set qp
    // value forces it too): a custom rc=constqp override can leave a positive configured bitrate that NVENC
    // never applies, so such a session must not follow rates at all.
    const bool constantQp = ReadNvencInt(context, "rc", -1) == 0;
    ledger_.Reset(config);
    if (config.enabled && context->extradata && context->extradata_size > 0)
        ledger_.ObserveExtradata(context->extradata, static_cast<size_t>(context->extradata_size));
    rates_.Reset(ledger_.Enabled() && !constantQp ? fps_ : 0, context->bit_rate, context->rc_max_rate, live_);
    StartReserve(context, constantQp);
    reconfigsSeen_ = ReadNvencInt(context, "bitrate_reconfigs", 0);
    reconfigureFailuresSeen_ = ReadNvencInt(context, "bitrate_reconfig_failures", 0);
    ratesChanged_ = false;
    reducedSharePending_ = false;
    acceptedRates_ = {context->bit_rate, context->rc_max_rate};
    configuredRates_ = acceptedRates_;
    byteShare_ = 1.0;
    appliedByteShare_ = 1.0;
    byteShareUsed_ = false;
    byteShareReduced_.store(false, std::memory_order_relaxed);
    rejectedRates_ = {};
    rejections_.store(0, std::memory_order_release);
    rejectionsHandled_ = 0;
    if (!unitPacket_)
        unitPacket_ = av_packet_alloc();
    started_ = true;
    armedLogged_ = false;
    windowStart_ = ledger_.Stats();
    lastWindowLogMs_ = GetTickCount64();
    forcedKeyframes_ = 0;
    if (ledger_.Enabled()) {
        DLL_Log(
            "[AV1 ShowExisting] enabled (%s): repeat slots re-show the previous frame without an encode; "
            "NVENC GOP %lld encoded frames, CE forces a key after %lld slots; arms after %u verified frames; "
            "ledger bound %u; bitrate follows encoded frames%s (base %lld/%lld bps, %s)",
            live_ ? "live" : "file", static_cast<long long>(gop_), static_cast<long long>(capSlots_), pipelineDepth_,
            config.maxPendingShowExisting, live_ ? ", at most x1.10 of the target in any second" : "",
            static_cast<long long>(context->bit_rate), static_cast<long long>(context->rc_max_rate),
            rates_.Active() ? "IDR-free reconfigure" : "constant QP, nothing to scale");
    } else if (std::strcmp(ledger_.DisabledReason(), "codec") != 0) {
        DLL_Log("[AV1 ShowExisting] disabled: reason=%s; repeats re-encode the cached frame", ledger_.DisabledReason());
    }
    Publish();
}

void Av1ShowExistingSession::StartReserve(AVCodecContext* context, bool constantQp) {
    reserve_ = EncoderBitrateReserve{};
    restartFailuresSeen_ = ReadNvencInt(context, "rate_control_reset_failures", -1);
    // Where NVENC itself holds frames back, a keyframe is not the next one it encodes.
    const bool nvencHoldsFrames =
        encoderLookahead_ || (context->max_b_frames > 0 && ReadNvencInt(context, "picture_order_active", 0) == 0);
    // Changing the bitrate of an H.264 or HEVC session costs a keyframe, so it waits for one that is due. It works
    // only where NVENC applies rate changes at all: without dynamic bitrate support FFmpeg skips the
    // reconfiguration, and a reduction would never reach the encoder. Constant QP skips it too.
    const bool dynamicBitrate = ReadNvencInt(context, "dyn_bitrate_supported", 0) == 1;
    byteShareWorks_ = !live_ && !constantQp && restartFailuresSeen_ >= 0 && dynamicBitrate && !nvencHoldsFrames &&
                      context->bit_rate > 0 && context->gop_size >= 2 && context->gop_size <= INT_MAX / 4;
    if (!reserveWanted_ || restartFailuresSeen_ < 0)
        return;  // not VBR, or not an NVENC encoder with tools/patches/ffmpeg/0013
    if (!nvencHoldsFrames)
        reserve_.Reset(fps_, context->bit_rate, context->rc_max_rate, context->gop_size);
    if (reserve_.Active()) {
        DLL_Log("[BitrateReserve] enabled: quiet parts save up at most %.0f Mbit, %.0f s at the maximum "
                "(average %.1f, maximum %.1f Mbps)",
                reserve_.CapacityBits() / 1e6, EncoderBitrateReserve::kReserveSeconds,
                static_cast<double>(context->bit_rate) / 1e6, static_cast<double>(context->rc_max_rate) / 1e6);
    } else {
        DLL_Log("[BitrateReserve] off: %s", nvencHoldsFrames
                                                ? "NVENC does the lookahead or orders the B-frames"
                                                : "needs a maximum above the average and regular keyframes");
    }
}

void Av1ShowExistingSession::BoundSavings(AVCodecContext* context, const AVFrame* frame) {
    if (!started_ || !reserve_.Active() || !frame)
        return;
    const int64_t failures = ReadNvencInt(context, "rate_control_reset_failures", restartFailuresSeen_);
    if (failures > restartFailuresSeen_) {
        restartFailuresSeen_ = failures;
        reserve_.Disable();
        DLL_Log("[BitrateReserve] off: NVENC refused to start its rate control anew");
        return;
    }
    if (reserve_.OnSend(context->bit_rate, frame->pict_type == AV_PICTURE_TYPE_I))
        av_opt_set_int(context->priv_data, "reset_rate_control", 1, 0);
}

void Av1ShowExistingSession::Stop() {
    if (started_)
        LogSummary();
    started_ = false;
    pendingPublished_.store(0, std::memory_order_release);
}

void Av1ShowExistingSession::Publish() {
    pendingPublished_.store(ledger_.PendingShowExisting(), std::memory_order_release);
}

// FFmpeg reconfigures NVENC inside the send when the context's rates differ
// from the session's. It would retry refused rates with every frame, so the
// context goes back to the last ones NVENC took.
void Av1ShowExistingSession::BeforeSend(AVCodecContext* context, const Av1SubmitRates& rates) {
    if (!started_)
        return;
    // Settle the outcome of the change the context still holds before anything replaces its rates: a receive can
    // complete a pending submission's reconfiguration during a drain (encode.c pushes it to the codec from there),
    // and that counter advance belongs to the outstanding change, not to the rates installed here.
    ObserveOutstandingChange(context);
    if (rates == Av1SubmitRates{} || rates == rejectedRates_)
        return;
    const Av1SubmitRates next{rates.bitRate > 0 ? rates.bitRate : context->bit_rate,
                              rates.maxRate > 0 ? rates.maxRate : context->rc_max_rate};
    if (next == Av1SubmitRates{context->bit_rate, context->rc_max_rate})
        return;
    context->bit_rate = next.bitRate;
    context->rc_max_rate = next.maxRate;
    ratesChanged_ = true;
    reducedSharePending_ = rates.carriesReducedShare;
}

void Av1ShowExistingSession::AfterSend(AVCodecContext* context, bool sent) {
    // The frame never reached the encoder, so FFmpeg ran no reconfiguration: the context still holds rates NVENC has
    // not taken, and their outcome stays outstanding for the next send that reaches the encoder.
    if (!sent)
        return;
    ObserveOutstandingChange(context);
}

// Attributes a reconfiguration outcome observed since the last check to the change the context still holds. The
// counters advance when FFmpeg runs the reconfiguration, which a receive does as well as a send (encode.c pushes a
// pending submission to the codec from there), so sends, drains and the finalization flush all observe them, and
// BeforeSend observes before replacing the rates: every advance is attributed to the rates that caused it.
void Av1ShowExistingSession::ObserveOutstandingChange(AVCodecContext* context) {
    if (!ratesChanged_)
        return;
    const Av1SubmitRates applied{context->bit_rate, context->rc_max_rate};
    const int64_t reconfigs = ReadNvencInt(context, "bitrate_reconfigs", reconfigsSeen_);
    const int64_t failures = ReadNvencInt(context, "bitrate_reconfig_failures", reconfigureFailuresSeen_);
    if (failures > reconfigureFailuresSeen_) {
        // NVENC refused a reconfiguration outright.
        reconfigsSeen_ = reconfigs;
        reconfigureFailuresSeen_ = failures;
        ratesChanged_ = false;
        rejectedRates_ = applied;
        context->bit_rate = acceptedRates_.bitRate;
        context->rc_max_rate = acceptedRates_.maxRate;
        reducedSharePending_ = false;
        rejections_.fetch_add(1, std::memory_order_acq_rel);
        // NVENC refused a rate change: bitrate-following cannot work in this session. The CFR budget must shed frames
        // instead of waiting for reductions that never come.
        if (byteShareWorks_.exchange(false, std::memory_order_acq_rel))
            DLL_Log("[VideoEncoder] NVENC refused a bitrate change; the bitrate no longer follows the writer");
        return;
    }
    if (reconfigs > reconfigsSeen_) {
        // Observed: NVENC applied a reconfiguration. A send returns success while its submission is still pending
        // inside the encoder (avcodec_send_frame swallows EAGAIN from the receive, encode.c), so only the advanced
        // success counter confirms that these rates reached NVENC - the absence of a failure confirms nothing.
        reconfigsSeen_ = reconfigs;
        ratesChanged_ = false;
        acceptedRates_ = applied;
        // Confirmed: the rates the outstanding change carried reached NVENC.
        if (reducedSharePending_)
            byteShareReduced_.store(true, std::memory_order_release);
        reducedSharePending_ = false;
        return;
    }
    // Neither counter moved: the submission is still pending inside the encoder (a full surface pool lets the send
    // return success without running the reconfiguration), or the rate control never reconfigures at all (constant
    // QP). The change stays outstanding; a later observation confirms or refuses it.
}

void Av1ShowExistingSession::CheckRejectedRates() {
    const uint64_t rejections = rejections_.load(std::memory_order_acquire);
    if (rejections == rejectionsHandled_)
        return;
    rejectionsHandled_ = rejections;
    const double refused = rates_.Current().factor;
    rates_.OnRejected();
    DLL_Log("[AV1 ShowExisting] NVENC rejected bitrate x%.2f; capped at x%.2f for this session", refused,
            rates_.Current().factor);
}

Av1SubmitRates Av1ShowExistingSession::PrepareSubmit(AVFrame* frame) {
    if (!started_ || !frame)
        return {};
    CheckRejectedRates();
    // NVENC keys the first frame and every gop-th encoded frame after a key,
    // forced keys included (measured: forced key at 100, own key at 340).
    bool key = !anySubmit_ || encodedAfterKey_ + 1 >= gop_;
    if (eligible_) {
        const bool forced = anySubmit_ && slotsAfterKey_ + 1 >= capSlots_;
        frame->pict_type = forced ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
        forcedKeyframes_ += forced ? 1 : 0;
        key = key || forced;
    }
    anySubmit_ = true;
    encodedAfterKey_ = key ? 0 : encodedAfterKey_ + 1;
    slotsAfterKey_ = key ? 0 : slotsAfterKey_ + 1;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ledger_.OnFrameSubmitted(frame->pts, key);
        Publish();
    }
    cacheHoldsLastSubmit_ = false;
    rates_.ObserveSlot(true);
    LogWindow(GetTickCount64(), false);
    return RatesForSubmit(key);
}

// Every frame carries them, so a change survives a frame that is dropped.
Av1SubmitRates Av1ShowExistingSession::RatesForSubmit(bool key) {
    if (key && byteShareWorks_ && appliedByteShare_ != byteShare_) {
        const auto log = byteShareLog_.Observe(byteShare_ < appliedByteShare_ ? 1 : 2, GetTickCount64());
        appliedByteShare_ = byteShare_;
        byteShareUsed_ = true;
        if (log) {
            DLL_Log("[VideoEncoder] bitrate x%.2f from this keyframe on (the writer is too slow for more)%s",
                    appliedByteShare_, ce::log_meter::SuppressedNote(log.suppressed).c_str());
        }
    }
    if (!rates_.Active() && !byteShareUsed_)
        return {};
    const Av1SubmitRates base =
        rates_.Active() ? Av1SubmitRates{rates_.Current().bitRate, rates_.Current().maxRate} : configuredRates_;
    const auto scaled = [this](int64_t rate) {
        return static_cast<int64_t>(static_cast<double>(rate) * appliedByteShare_);
    };
    // The reduced share rides with these rates until the encoder thread confirms the send applied them (AfterSend);
    // until then a requested share has reached nothing.
    return {scaled(base.bitRate), scaled(base.maxRate), appliedByteShare_ < 1.0};
}

void Av1ShowExistingSession::OnSubmitDropped(int64_t pts) {
    if (!started_)
        return;
    std::lock_guard<std::mutex> lock(mutex_);
    ledger_.OnFrameDropped(pts);
    // NVENC never counted it, so the keyframe prediction is off from here on.
    if (ledger_.Enabled()) {
        if (ledger_.Armed()) {
            DLL_Log(
                "[AV1 ShowExisting] disarmed: the submit at pts=%lld never reached the encoder; repeats "
                "re-encode from now on",
                static_cast<long long>(pts));
        }
        ledger_.Disarm("submit_dropped");
    }
    Publish();
}

bool Av1ShowExistingSession::TryRepeat(int64_t pts, bool pixelsDiffer, const PacketSink& sink) {
    if (!started_)
        return false;
    std::unique_lock<std::mutex> lock(mutex_);
    Av1PacketPlan plan;
    Av1RepeatReencodeReason reason{};
    const bool keyframeDue = slotsAfterKey_ + 1 >= capSlots_;
    if (!ledger_.TryCommitShowExisting(pts, pixelsDiffer || !cacheHoldsLastSubmit_, keyframeDue, &plan, &reason)) {
        if (plan.violation)
            DLL_Log("[AV1 ShowExisting] disarmed: reason=%s; repeats re-encode from now on", plan.violation);
        return false;
    }
    EmitUnits(plan, sink);
    Publish();
    lock.unlock();
    ++slotsAfterKey_;
    // A change it causes travels with the next frame.
    rates_.ObserveSlot(false);
    LogWindow(GetTickCount64(), false);
    return true;
}

void Av1ShowExistingSession::EmitUnits(const Av1PacketPlan& plan, const PacketSink& sink) {
    for (const auto& unit : plan.after) {
        if (!unitPacket_ || av_new_packet(unitPacket_, unit.size) < 0) {
            DLL_Log("[AV1 ShowExisting] could not allocate a %u-byte unit for pts=%lld", unit.size,
                    static_cast<long long>(unit.pts));
            continue;
        }
        std::memcpy(unitPacket_->data, unit.bytes.data(), unit.size);
        unitPacket_->pts = unit.pts;
        unitPacket_->dts = unit.pts;
        unitPacket_->duration = 1;
        unitPacket_->flags = 0;
        sink(unitPacket_);
        av_packet_unref(unitPacket_);
    }
}

void Av1ShowExistingSession::WritePacket(AVPacket* packet, const PacketSink& sink) {
    if (!started_) {
        sink(packet);
        return;
    }
    reserve_.OnPacket(static_cast<uint64_t>(std::max(0, packet->size)));
    std::lock_guard<std::mutex> lock(mutex_);
    const Av1PacketPlan plan = ledger_.OnEncoderPacket(packet->pts, packet->data, static_cast<size_t>(packet->size));
    if (plan.violation) {
        DLL_Log("[AV1 ShowExisting] disarmed at pts=%lld: reason=%s holdSlots=%lld; repeats re-encode from now on",
                static_cast<long long>(packet->pts), plan.violation, static_cast<long long>(plan.holdSlots));
    }
    packet->duration = Av1HeldPacketDuration(packet->duration, plan.holdSlots);
    heldSlotsInSink_ = std::max<int64_t>(0, plan.holdSlots);
    sink(packet);
    heldSlotsInSink_ = 0;
    EmitUnits(plan, sink);
    if (!armedLogged_ && ledger_.Armed()) {
        armedLogged_ = true;
        const auto& sequence = ledger_.Sequence();
        DLL_Log(
            "[AV1 ShowExisting] armed after %llu verified packets (orderHintBits=%u frameIds=%d "
            "decoderModel=%d)",
            static_cast<unsigned long long>(ledger_.Stats().packetsVerified), sequence.orderHintBits,
            sequence.frameIdNumbersPresent, sequence.decoderModelInfoPresent);
    }
    Publish();
}

void Av1ShowExistingSession::LogWindow(uint64_t nowMs, bool force) {
    if (!force && nowMs - lastWindowLogMs_ < kWindowLogIntervalMs)
        return;
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ledger_.Enabled() && !force)
        return;
    const auto& stats = ledger_.Stats();
    DLL_Log(
        "[AV1 ShowExisting] %s: shown=%llu reencoded=%s pendingPeak=%u holds=%llu armed=%d "
        "bitrate=x%.2f (max x%.2f, changes=%llu, peakCapped=%llu, rejected=%llu) forcedKeys=%llu",
        force ? "summary" : "window", static_cast<unsigned long long>(stats.written - windowStart_.written),
        ReencodeBreakdown(stats, windowStart_).c_str(), stats.pendingPeak,
        static_cast<unsigned long long>(stats.holdSlots), ledger_.Armed(), rates_.Current().factor,
        rates_.MaxAppliedFactor(), static_cast<unsigned long long>(rates_.Changes()),
        static_cast<unsigned long long>(rates_.PeakCapped()), static_cast<unsigned long long>(rates_.Rejections()),
        static_cast<unsigned long long>(forcedKeyframes_));
    lastWindowLogMs_ = nowMs;
    if (!force)
        windowStart_ = stats;
}

void Av1ShowExistingSession::LogSummary() {
    if (reserve_.CapacityBits() > 0.0) {
        DLL_Log("[BitrateReserve] summary: restarts=%llu saved=%.0f of %.0f Mbit%s",
                static_cast<unsigned long long>(reserve_.Restarts()), reserve_.SavedBits() / 1e6,
                reserve_.CapacityBits() / 1e6, reserve_.Active() ? "" : " (switched off)");
    }
    if (!ledger_.Enabled() && ledger_.Stats().written == 0)
        return;
    windowStart_ = Av1ShowExistingStats{};
    LogWindow(GetTickCount64(), true);
}

}  // namespace ce::media
