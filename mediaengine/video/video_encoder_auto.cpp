#include "video_encoder_internal.h"

// encoder=auto inside one VideoEncoder (llm-wiki/encoder-auto-selection.md).
// Init leaves a provisional concrete name; the GPU that will encode decides the
// real one here, before the codec is opened. An opened encoder is never
// switched: the choice changes only while initDone is false.

namespace {

// The adapter the encoder runs (or will run) on: its own device, else the
// inject source's GPU, else the shared screen-grab device. False while none is
// known yet.
bool EncodeAdapterLuid(ID3D11Device* encoderDevice, ID3D11Device* sharedDevice, int32_t luidLow, int32_t luidHigh,
                       LUID* luid) {
    if (encoderDevice)
        return ce::media::AdapterLuidOfDevice(encoderDevice, luid);
    if (luidLow != 0 || luidHigh != 0) {
        luid->LowPart = static_cast<DWORD>(luidLow);
        luid->HighPart = static_cast<LONG>(luidHigh);
        return true;
    }
    return ce::media::AdapterLuidOfDevice(sharedDevice, luid);
}

}  // namespace

// With `retireCurrent` the current choice failed its real open on this GPU and
// is excluded; returns true only when a different encoder replaced it.
// Otherwise returns false only when the replacement codec context could not be
// allocated.
bool VideoEncoder::ResolveAutoEncoder(const char* site, bool retireCurrent) {
    if (autoEncoder.request.empty() || initDone)
        return !retireCurrent;
    LUID luid = {};
    if (!EncodeAdapterLuid(d3d11Device, instance.sharedDevice, luidLow, luidHigh, &luid))
        return !retireCurrent;

    if (autoEncoder.resolved && !ce::media::SameAdapterLuid(luid, autoEncoder.adapter)) {
        autoEncoder.excluded.clear();  // exclusions belong to the GPU they failed on
        autoEncoder.resolved = false;
    }
    if (retireCurrent) {
        autoEncoder.excluded.push_back(savedConfig.encoder);
        autoEncoder.resolved = false;
        DLL_Log("[EncoderAuto] %s: %s failed its real open; retrying with the next candidate (excluded=%zu)", site,
                savedConfig.encoder.c_str(), autoEncoder.excluded.size());
    }
    if (autoEncoder.resolved)
        return true;

    const ce::media::AutoEncoderResolution resolution =
        ce::media::ResolveAutoEncoderForAdapter(autoEncoder.request, luid, savedConfig,
                                                instance.autoEncoderLastResolutions, autoEncoder.excluded);
    DLL_Log("%s site=%s", resolution.log.c_str(), site);
    autoEncoder.resolved = true;
    autoEncoder.adapter = luid;
    if (resolution.tenBit) {
        autoEncoder.tenBit.encoder = resolution.encoder;
        autoEncoder.tenBit.adapter = luid;
        autoEncoder.tenBit.refused = false;
    }
    if (resolution.encoder.empty()) {
        // Nothing opens here: keep the current name so the real open reports
        // the concrete failure instead of a missing codec.
        return !retireCurrent;
    }
    if (resolution.encoder == savedConfig.encoder)
        return !retireCurrent;

    const AVCodec* codec = avcodec_find_encoder_by_name(resolution.encoder.c_str());
    if (!codec)
        return false;
    DLL_Log("[EncoderAuto] %s: encoder %s -> %s", site, savedConfig.encoder.c_str(), resolution.encoder.c_str());
    savedConfig.encoder = resolution.encoder;
    if (!codecCtx)
        return true;  // Start() or a later EnsureDevice allocates it by name
    return ReplaceVideoCodecContext(codec, site);
}

// bit_depth=auto and a 10-bit SDR source: finds out whether the encoder records 10-bit here, before anything is laid
// out for it. What the settings rule out needs no graphics card; the rest is opened once per process, since H.264 (and
// HEVC on old cards) has 10-bit on some generations of a vendor only.
void VideoEncoder::ResolveEncoderTenBit(const char* site, bool input10Bit, bool hdrOutput) {
    const bool source10Bit = input10Bit || sourcePrefers10Bit_.load(std::memory_order_relaxed);
    if (initDone || hdrOutput || !source10Bit || savedConfig.bitDepth == "10" || savedConfig.bitDepth == "8")
        return;
    LUID luid = {};
    const bool adapterKnown = EncodeAdapterLuid(d3d11Device, instance.sharedDevice, luidLow, luidHigh, &luid);
    ce::media::EncoderTenBitAnswer& answer = autoEncoder.tenBit;
    if (answer.encoder == savedConfig.encoder && (!adapterKnown || ce::media::SameAdapterLuid(answer.adapter, luid)))
        return;
    std::string reason = ce::video::TenBitRefusal(savedConfig);
    if (reason.empty()) {
        if (!adapterKnown)
            return;
        const ce::media::AutoEncoderResolution probed =
            ce::media::ProbeEncoderTenBitSdr(savedConfig.encoder, luid, savedConfig);
        DLL_Log("%s site=%s", probed.log.c_str(), site);
        if (!probed.encoder.empty() && !probed.tenBit)
            reason = "this graphics card opens it with 8-bit only";
    }
    answer.encoder = savedConfig.encoder;
    answer.adapter = luid;
    answer.refused = !reason.empty();
    if (answer.refused)
        DLL_Log("[VideoEncoder] bit_depth=auto: 10-bit SDR source is recorded as 8-bit with %s (%s) site=%s",
                savedConfig.encoder.c_str(), reason.c_str(), site);
}

// Pools and the Quick Sync derivation belong to the previous attempt's route
// (bridge device or CE's); EnsureDevice rebuilds them for the new context.
bool VideoEncoder::ReplaceVideoCodecContext(const AVCodec* codec, const char* site) {
    FreeVideoCodecContext();
    ReleaseEncoderFramesContexts();
    codecCtx = codec ? avcodec_alloc_context3(codec) : nullptr;
    if (!codecCtx) {
        DLL_Log("[VideoEncoder] %s: failed to allocate the %s codec context", site, savedConfig.encoder.c_str());
        return false;
    }
    return true;
}

// The first frame and a format-mode change run Init again on savedConfig, whose
// encoder is already the provisional or resolved concrete name. Init alone would
// drop the auto request with it, and with it the reselection on the encoding GPU
// and the retry after a failed real open; the binding (exclusions included)
// survives instead. Only a new recording's Init starts a fresh binding.
bool VideoEncoder::ReinitWithSavedConfig(int frameWidth, int frameHeight) {
    const ce::media::AutoEncoderBinding binding = autoEncoder;
    const bool withoutMotionSearch = motionSearchGivenUp;
    const bool ok =
        Init(savedConfig, frameWidth, frameHeight, savedConfig.fps ? savedConfig.fps : 60, onPacket);
    autoEncoder = binding;
    motionSearchGivenUp = withoutMotionSearch;
    if (!autoEncoder.request.empty())
        DLL_Log("[EncoderAuto] reinit: request=%s kept with encoder=%s resolved=%d excluded=%zu ok=%d",
                autoEncoder.request.c_str(), savedConfig.encoder.c_str(), autoEncoder.resolved ? 1 : 0,
                autoEncoder.excluded.size(), ok ? 1 : 0);
    return ok;
}

bool VideoEncoder::EnsureDevice() {
    for (;;) {
        if (EnsureDeviceOnce())
            return true;
        // Only a failed hardware open (codecOpenFailed) before the stream was
        // committed to the container is retried; configuration errors fail the
        // same way for every candidate. The motion search is given up once per
        // candidate and each other retry excludes one, so this ends with the list.
        if (!codecOpenFailed || stream)
            return false;
        if (!GiveUpMotionSearchForOpen()) {
            if (!ResolveAutoEncoder("open-failed", true))
                return false;
            motionSearchGivenUp = false;  // the last one did not open without it either: it was not the reason
        }
        codecOpenFailed = false;
    }
}
