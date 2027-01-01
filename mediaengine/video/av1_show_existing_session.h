#pragma once

// VideoEncoder's AV1 show-existing repeats: eligibility at codec open,
// CE-owned keyframes, the submit ledger, bitrate compensation and the packets
// written behind each NVENC packet. Two threads use it: the capture thread
// decides per output slot (PrepareSubmit, TryRepeat, windows), the thread that
// drives the encoder applies rates, reports drops and writes packets. The
// ledger and the order of written units are shared, so one lock covers both,
// held while a packet sink runs. The finalize flush runs on the writer thread
// after both stopped.
// Design, measurements and rules: llm-wiki/nvenc-encoding.md "AV1
// show-existing repeats".
//
// It is also the one place that touches the rate control of an open NVENC
// session, so the bitrate reserve of VBR files (encoder_bitrate_reserve.h)
// works through it, with every NVENC codec, with or without such repeats.

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "av1_show_existing.h"
#include "common/logging/log_meter.h"
#include "encoder_bitrate_reserve.h"
#include "encoder_rate_compensation.h"

struct AVCodec;
struct AVCodecContext;
struct AVDictionary;
struct AVFrame;
struct AVPacket;

namespace ce::media {

struct Av1ShowExistingInputs {
    std::string encoder;
    bool vfr = false;
    bool liveOutput = false;
    int fps = 0;
    int keyframeIntervalSeconds = 0;
    int maxBFrames = 0;
    bool lookaheadActive = false;
    bool variableBitrate = false;  // rate_control=vbr: a file bounds what it saves up
    std::vector<std::string> customOptionKeys;
};

// The encoder's rates from one frame on; 0 leaves a rate as it is. Decided when
// the frame is handed over, applied right before the encoder gets it.
struct Av1SubmitRates {
    int64_t bitRate = 0;
    int64_t maxRate = 0;
    // These rates embed a reduced byte share. Not part of the comparison: it says how the rates were derived, and
    // submits with equal rates are interchangeable for the encoder. Published as ByteShareReduced() once the
    // encoder thread confirms the send applied them.
    bool carriesReducedShare = false;
    bool operator==(const Av1SubmitRates& other) const {
        return bitRate == other.bitRate && maxRate == other.maxRate;
    }
};

// nullptr when the session may use show-existing repeats, else a stable reason.
const char* Av1ShowExistingIneligibleReason(const Av1ShowExistingInputs& inputs, const AVCodec* codec);

class Av1ShowExistingSession {
public:
    using PacketSink = std::function<void(AVPacket*)>;

    ~Av1ShowExistingSession();

    // Before avcodec_open2: when eligible, asks for IDR-free bitrate changes
    // and IDR keyframes when CE forces one. NVENC keeps its own GOP: it
    // counts encoded frames, so CE predicts its keyframes and forces one only
    // when repeats stretched a GOP to twice the keyframe interval (a GOP cut
    // short by a forced key costs NVENC rate control, measured).
    void Configure(const Av1ShowExistingInputs& inputs, const AVCodec* codec, AVDictionary** options);
    // After avcodec_open2 succeeded.
    void Start(AVCodecContext* context, uint32_t pipelineDepth);
    void Stop();

    // Every frame handed to the encoder, before the hand-off: predicts or
    // forces its keyframe and returns the rates it is to be encoded with.
    Av1SubmitRates PrepareSubmit(AVFrame* frame);
    // On the encoder's thread, around the send of a prepared frame. `sent` when the send reached the encoder:
    // only then can FFmpeg have run the reconfiguration, whose outcome the bitrate_reconfigs and
    // bitrate_reconfig_failures counters report. A send that returned success while neither counter advanced
    // leaves the change outstanding: the submission is still pending inside the encoder, and a later observation
    // confirms or refuses it. BeforeSend settles any outcome observed since the last check before replacing the
    // context's rates, so a counter advance is always attributed to the change that caused it, not to the rates
    // installed next.
    void BeforeSend(AVCodecContext* context, const Av1SubmitRates& rates);
    void AfterSend(AVCodecContext* context, bool sent);
    // After a drain of encoder packets and at the finalization flush: a receive pushes a submission that was still
    // pending inside the encoder (encode.c), so its reconfiguration can complete outside any send. Observes the
    // counters and confirms or refuses the outstanding change against the rates the context still holds, so a
    // reduction confirmed during the last drain still publishes. Runs on the encoder thread for drains and on the
    // writer thread for the flush, which the stop order reaches only after the encoder thread ended.
    void ObserveOutstandingChange(AVCodecContext* context);
    // Between the two: asks for a new start of the rate control when `frame` is
    // a keyframe and the savings would outgrow the reserve.
    void BoundSavings(AVCodecContext* context, const AVFrame* frame);
    void OnSubmitDropped(int64_t pts);
    // The repeat cache now holds exactly the frame sent to the encoder last.
    void NoteRepeatCacheHoldsLastSubmit() {
        cacheHoldsLastSubmit_ = true;
    }
    // A repeat slot: true when it was committed as a show-existing unit and
    // must not be encoded. `pixelsDiffer` when the repeat would not show the
    // frame sent to the encoder last.
    bool TryRepeat(int64_t pts, bool pixelsDiffer, const PacketSink& sink);
    // Writes an encoder packet and the show-existing units committed behind it.
    void WritePacket(AVPacket* packet, const PacketSink& sink);
    // While the sink writes an encoder packet: the committed slots it holds
    // beyond its own, already added to its duration. The writer's duration
    // ceiling must admit them (CfrVideoPacketDurationCeilingSlots). 0 for
    // every other packet and outside the sink.
    int64_t HeldSlotsInSink() const {
        return heldSlotsInSink_;
    }

    uint32_t PendingSlots() const {
        return pendingPublished_.load(std::memory_order_acquire);
    }
    // The factor on the encoder's configured rate; 1 without free repeats.
    double CurrentRateFactor() const {
        return rates_.Current().factor;
    }
    // The part of its bytes the recording may produce while the writer cannot keep up. The bitrates follow with the
    // next keyframe.
    void SetByteShare(double share) {
        byteShare_ = share;
    }
    bool FollowsByteShare() const {
        return byteShareWorks_.load(std::memory_order_relaxed);
    }
    // Sticky: a reduced share really went to the encoder - confirmed on the encoder thread when the send carrying
    // the reduced rates was accepted, not when it was requested or handed over. Accepted means the success counter
    // advanced: a send returns success while its submission is still pending inside the encoder, and only the
    // observed reconfiguration confirms the rates reached NVENC. The recording manifest marks the encoder settings
    // as changed by this, so a stop before the next keyframe (which applies nothing) leaves it clear.
    bool ByteShareReduced() const {
        return byteShareReduced_.load(std::memory_order_acquire);
    }
    void LogWindow(uint64_t nowMs, bool force);
    void LogSummary();

private:
    void CheckRejectedRates();
    void StartReserve(AVCodecContext* context, bool constantQp);
    Av1SubmitRates RatesForSubmit(bool key);
    void EmitUnits(const Av1PacketPlan& plan, const PacketSink& sink);
    void Publish();

    int fps_ = 0;
    const char* ineligibleReason_ = "not_configured";
    bool eligible_ = false;
    bool live_ = false;
    int64_t gop_ = 0;       // NVENC GOP in encoded frames
    int64_t capSlots_ = 0;  // longest GOP in output slots before CE forces a key
    int64_t encodedAfterKey_ = 0;
    int64_t slotsAfterKey_ = 0;
    bool anySubmit_ = false;
    uint32_t pipelineDepth_ = 0;
    bool started_ = false;
    Av1ShowExistingRepeats ledger_;
    SubmittedRateCompensation rates_;
    bool reserveWanted_ = false;
    bool encoderLookahead_ = false;
    EncoderBitrateReserve reserve_;  // encoder's thread between Start() and Stop()
    int64_t restartFailuresSeen_ = 0;
    bool cacheHoldsLastSubmit_ = false;
    // Capture thread, SetByteShare.
    std::atomic<bool> byteShareWorks_{false};
    std::atomic<bool> byteShareReduced_{false};
    double byteShare_ = 1.0;
    double appliedByteShare_ = 1.0;
    bool byteShareUsed_ = false;  // from then on every frame names its rates
    ce::log_meter::ChangeGate byteShareLog_;
    Av1SubmitRates configuredRates_;
    // Encoder's thread, and the writer thread at the finalization flush once the stop order has ended the encoder
    // thread: what the context held before the last change, and the rates NVENC refused, which frames handed over
    // earlier may still carry.
    bool ratesChanged_ = false;
    bool reducedSharePending_ = false;  // the outstanding change embeds a reduced byte share
    Av1SubmitRates acceptedRates_;
    Av1SubmitRates rejectedRates_;
    // Both reconfiguration counters as last observed (tools/patches/ffmpeg/0005): a changed rate is confirmed
    // only when the success counter advanced, refused when the failure counter did, and outstanding while
    // neither moved. Observed after every send and drain, at the finalization flush, and in BeforeSend before it
    // replaces the context's rates, so every advance is attributed to the change that caused it.
    int64_t reconfigsSeen_ = 0;
    int64_t reconfigureFailuresSeen_ = 0;
    std::atomic<uint64_t> rejections_{0};
    uint64_t rejectionsHandled_ = 0;  // capture thread
    std::mutex mutex_;                // ledger_, unit order, unitPacket_, heldSlotsInSink_
    AVPacket* unitPacket_ = nullptr;
    int64_t heldSlotsInSink_ = 0;
    std::atomic<uint32_t> pendingPublished_{0};
    bool armedLogged_ = false;
    uint64_t lastWindowLogMs_ = 0;
    Av1ShowExistingStats windowStart_;
    uint64_t forcedKeyframes_ = 0;
};

}  // namespace ce::media
