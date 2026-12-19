// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// Pass 2 of a replay save: create the staging output, apply the plan to every packet, and publish the finished file.
// The container options are the ones every other output here uses, so a replay clip has the same crash behaviour
// (short clusters / fragments) and the same microsecond Matroska timestamps as a recording.

#include <windows.h>

#include "mediaengine/mux/replay_buffer_internal.h"

#include "common/capture/reserved_capture_output.h"
#include "common/logging/log_privacy.h"
#include "mediaengine/engine/mediaengine.h"
#include "mediaengine/mux/crash_safe_muxing.h"
#include "mediaengine/mux/matroska_timing.h"

extern "C" {
#include <libavutil/error.h>
#include <libavutil/intreadwrite.h>
}

#include <algorithm>
#include <cctype>
#include <cstring>
#include <limits>
#include <string>
#include <system_error>
#include <vector>

namespace ce::mux {

namespace replay_detail {

namespace {

bool Canceled(const volatile long* cancel) {
    return cancel && *cancel != 0;
}

// FFmpeg polls this during blocking writes.
int InterruptRequested(void* opaque) {
    return Canceled(static_cast<const volatile long*>(opaque)) ? 1 : 0;
}

std::string NormalizeContainer(const std::string& container) {
    std::string value;
    value.reserve(container.size());
    for (const char character : container) {
        const unsigned char lowered = static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(character)));
        if (lowered == '.' || std::isspace(lowered))
            continue;
        value.push_back(static_cast<char>(lowered));
    }
    if (value == "mp4")
        return "mp4";
    if (value == "mov")
        return "mov";
    return "mkv";  // matroska, mkv, and anything the config could not have produced
}

const char* MuxerNameFor(const std::string& container) {
    if (container == "mp4")
        return "mp4";
    if (container == "mov")
        return "mov";
    return "matroska";
}

struct OutputGuard {
    AVFormatContext* context = nullptr;
    ~OutputGuard() {
        if (!context)
            return;
        if (context->pb)
            avio_closep(&context->pb);
        avformat_free_context(context);
    }
    OutputGuard() = default;
    OutputGuard(const OutputGuard&) = delete;
    OutputGuard& operator=(const OutputGuard&) = delete;
};

const AudioTrackPlan* FindAudioPlan(const std::vector<AudioTrackPlan>& plans, int streamIndex) {
    for (const AudioTrackPlan& plan : plans) {
        if (plan.streamIndex == streamIndex)
            return &plan;
    }
    return nullptr;
}

// The end discard of the last kept packet (Matroska DiscardPadding). The head trim is container-level
// (initial_padding), so the start skip stays 0 and no container can apply it twice.
bool SetEndSkipSideData(AVPacket* packet, int64_t samples) {
    if (!packet)
        return false;
    size_t size = 0;
    uint8_t* side = av_packet_get_side_data(packet, AV_PKT_DATA_SKIP_SAMPLES, &size);
    if (samples <= 0) {
        // No discard: an encoder-set end skip from the original recording end must not survive into the clip.
        if (side && size >= 10) {
            AV_WL32(side, 0);
            AV_WL32(side + 4, 0);
            side[8] = 0;
            side[9] = 0;
        }
        return true;
    }
    if (!side || size < 10) {
        side = av_packet_new_side_data(packet, AV_PKT_DATA_SKIP_SAMPLES, 10);
        if (!side)
            return false;
        std::memset(side, 0, 10);
    }
    AV_WL32(side, 0);
    AV_WL32(side + 4, static_cast<uint32_t>(std::min<int64_t>(samples, std::numeric_limits<uint32_t>::max())));
    side[8] = 0;
    side[9] = 0;
    return true;
}

}  // namespace

}  // namespace replay_detail

ReplayBuffer::SaveResult ReplayBuffer::WriteSnapshotToFile(std::unique_ptr<ReplaySnapshot> snapshot,
                                                           const SaveOptions& options, const volatile long* cancel) {
    SaveResult result;
    if (!snapshot || !snapshot->impl || snapshot->impl->sources.empty() || snapshot->impl->videoStreamIndex < 0) {
        result.empty = true;
        result.errorDetail = "no snapshot";
        return result;
    }

    std::vector<replay_detail::PacketAction> actions;
    std::vector<replay_detail::AudioTrackPlan> audioPlans;
    int64_t clipStartUs = 0;
    int64_t commonEndUs = 0;
    std::string detail;
    const replay_detail::PlanStatus planned = replay_detail::BuildRemuxPlan(
        *snapshot, &actions, &audioPlans, &clipStartUs, &commonEndUs, &result.videoPackets, &detail, cancel);
    if (planned == replay_detail::PlanStatus::kCanceled) {
        result.errorDetail = "canceled";
        DLL_Log("[ReplayBuffer] save canceled before any output was written");
        return result;
    }
    if (planned == replay_detail::PlanStatus::kEmpty) {
        result.empty = true;
        result.errorDetail = detail;
        DLL_Log("[ReplayBuffer] save skipped: %s", detail.c_str());
        return result;
    }
    if (planned != replay_detail::PlanStatus::kPlanned) {
        result.errorDetail = detail;
        DLL_Log("[ReplayBuffer] ERROR: replay clip cannot be planned: %s", detail.c_str());
        return result;
    }
    for (const replay_detail::AudioTrackPlan& plan : audioPlans) {
        if (!plan.structExact)
            result.audioDegraded = true;
    }

    const std::string container = replay_detail::NormalizeContainer(options.container);
    const std::wstring extension(container.begin(), container.end());
    // The MP4 family has no per-stream priming field: its muxer turns the first packet's dts into the edit list's
    // media time, which is the head trim (a positive dts or none at all leaves the decoder delay in the clip).
    const bool editListPriming = container == "mp4" || container == "mov";
    std::filesystem::path outputDirectory = options.outputDirectory;
    if (outputDirectory.empty()) {
        std::error_code error;
        outputDirectory = std::filesystem::temp_directory_path(error);
        if (error) {
            result.errorDetail = "no output directory";
            DLL_Log("[ReplayBuffer] ERROR: replay clip has no output directory");
            return result;
        }
    }
    ce::capture_output::ReservedCaptureOutput staging =
        ce::capture_output::ReservedCaptureOutput::Reserve(outputDirectory, ce::capture_output::kReplayStagingPrefix,
                                                           extension);
    if (!staging || !staging.ReleaseToWriter()) {
        staging.CleanupOwnedFile();
        result.errorDetail = "cannot reserve the replay staging file";
        DLL_Log("[ReplayBuffer] ERROR: could not reserve a replay staging file in: %s",
                replay_detail::LogPath(outputDirectory).c_str());
        return result;
    }
    const std::string stagingPath = staging.Utf8Path();

    replay_detail::OutputGuard output;
    // Every failure drops the reservation, but only after the writer's handle is closed: an open file cannot be
    // deleted on Windows, and a replay save must never leave a staging file behind.
    auto abort = [&result, &output, &staging](const char* reason) {
        if (output.context) {
            if (output.context->pb)
                avio_closep(&output.context->pb);
            avformat_free_context(output.context);
            output.context = nullptr;
        }
        staging.CleanupOwnedFile();
        result.errorDetail = reason;
        return result;
    };
    if (avformat_alloc_output_context2(&output.context, nullptr, replay_detail::MuxerNameFor(container),
                                      stagingPath.c_str()) < 0 ||
        !output.context) {
        DLL_Log("[ReplayBuffer] ERROR: replay output context for container %s", container.c_str());
        return abort("cannot create the output context");
    }

    std::vector<int> outStreamFor(snapshot->impl->streams.size(), -1);
    std::vector<bool> audioStarted(snapshot->impl->streams.size(), false);
    for (size_t index = 0; index < snapshot->impl->streams.size(); ++index) {
        const replay_detail::StreamDescriptor& descriptor = snapshot->impl->streams[index];
        if (!descriptor.codecpar || (!descriptor.video && !descriptor.audio))
            continue;
        AVStream* stream = avformat_new_stream(output.context, nullptr);
        if (!stream || avcodec_parameters_copy(stream->codecpar, descriptor.codecpar) < 0) {
            DLL_Log("[ReplayBuffer] ERROR: replay stream %d metadata could not be copied", descriptor.index);
            return abort("cannot copy stream metadata");
        }
        stream->codecpar->codec_tag = 0;
        stream->time_base = descriptor.timeBase;
        stream->disposition = descriptor.disposition;
        av_dict_copy(&stream->metadata, descriptor.metadata, 0);
        outStreamFor[index] = stream->index;
        if (descriptor.video) {
            stream->avg_frame_rate = descriptor.avgFrameRate.num > 0 && descriptor.avgFrameRate.den > 0
                                         ? descriptor.avgFrameRate
                                         : AVRational{std::max(options.configuredFps, 0), 1};
            stream->r_frame_rate = stream->avg_frame_rate;
            continue;
        }
        const int sampleRate = descriptor.sampleRate > 0 ? descriptor.sampleRate : descriptor.codecpar->sample_rate;
        if (sampleRate <= 0) {
            DLL_Log("[ReplayBuffer] ERROR: replay audio stream %d has no sample rate", descriptor.index);
            return abort("audio stream has no sample rate");
        }
        // PCM is written in samples: one time-base tick is one sample, so a trim is exact.
        stream->time_base = AVRational{1, sampleRate};
        stream->avg_frame_rate = AVRational{0, 1};
        // PCM is cut by exact byte slices and needs no container priming - setting it would discard samples a second
        // time. Only the compressed codecs of a Matroska clip carry the trim as priming (CodecDelay) plus a trailing
        // discard (DiscardPadding); the MP4 family states the head trim through its edit list instead (see the packet
        // write below) and has no field either of these would reach.
        const bool pcmTrack = replay_detail::IsPcmCodec(descriptor.codecpar);
        const replay_detail::AudioTrackPlan* plan = replay_detail::FindAudioPlan(audioPlans, descriptor.index);
        if (pcmTrack || editListPriming || !plan) {
            stream->codecpar->initial_padding = 0;
            stream->codecpar->trailing_padding = 0;
        } else {
            stream->codecpar->initial_padding = plan->frontSkipSamples;
            stream->codecpar->trailing_padding =
                static_cast<int>(std::clamp<int64_t>(plan->tailSkipSamples, 0, std::numeric_limits<int>::max()));
        }
    }

    if (!ce::media::RequireMicrosecondMatroskaTimestampPrecision(output.context)) {
        DLL_Log("[ReplayBuffer] ERROR: the Matroska muxer refused microsecond timestamp precision");
        return abort("matroska timestamp precision");
    }
    // A clip is written in one go and dropped if that fails; no recovery looks for one. Hybrid's fragments would buy it
    // nothing, and its finished file is a regular one anyway.
    ce::media::ApplyCrashSafeMuxing(output.context, options.mp4Mode == ce::config::Mp4Mode::kHybrid
                                                        ? ce::config::Mp4Mode::kRegular
                                                        : options.mp4Mode);
    output.context->interrupt_callback.callback = &replay_detail::InterruptRequested;
    output.context->interrupt_callback.opaque = const_cast<long*>(cancel);
    if (avio_open2(&output.context->pb, stagingPath.c_str(), AVIO_FLAG_WRITE, &output.context->interrupt_callback,
                   nullptr) < 0) {
        DLL_Log("[ReplayBuffer] ERROR: the replay staging file could not be opened: %s",
                replay_detail::LogPath(staging.Path()).c_str());
        return abort("open output");
    }
    const int headerResult = avformat_write_header(output.context, nullptr);
    if (headerResult < 0) {
        char errorText[AV_ERROR_MAX_STRING_SIZE] = {};
        av_strerror(headerResult, errorText, sizeof(errorText));
        DLL_Log("[ReplayBuffer] ERROR: the replay container header was refused container=%s error=%d (%s)",
                container.c_str(), headerResult, errorText);
        const std::string headerDetail = std::string("header: ") + errorText;
        return abort(headerDetail.c_str());
    }

    replay_detail::SnapshotPacketSource source(*snapshot);
    size_t packetIndex = 0;
    int writeErrors = 0;
    int firstWriteError = 0;
    std::string firstWriteErrorContext;
    bool failed = false;
    while (!failed) {
        if (replay_detail::Canceled(cancel)) {
            detail = "canceled";
            failed = true;
            break;
        }
        replay_detail::SnapshotPacketView view;
        std::string readDetail;
        if (!source.Next(true, &view, &readDetail)) {
            if (!readDetail.empty()) {
                detail = readDetail;
                failed = true;
            }
            break;
        }
        const size_t index = packetIndex++;
        if (index >= actions.size()) {
            detail = "the snapshot packet stream changed while saving";
            failed = true;
            break;
        }
        const replay_detail::PacketAction& action = actions[index];
        if (action.kind == replay_detail::PacketActionKind::kDrop)
            continue;
        if (!view.packet || view.streamIndex < 0 || static_cast<size_t>(view.streamIndex) >= outStreamFor.size()) {
            detail = "packet payload unavailable";
            failed = true;
            break;
        }
        const int outIndex = outStreamFor[static_cast<size_t>(view.streamIndex)];
        if (outIndex < 0)
            continue;
        const replay_detail::StreamDescriptor& descriptor =
            snapshot->impl->streams[static_cast<size_t>(view.streamIndex)];
        AVPacket* packet = view.packet;
        packet->stream_index = outIndex;
        packet->pos = -1;
        packet->pts = action.pts;
        packet->dts = action.dts;
        packet->duration = action.duration;
        // An MP4-family track states its head trim as the edit list's media time, which its muxer takes from the first
        // packet's dts: starting that packet at -frontSkipSamples is the same cut Matroska writes as CodecDelay.
        if (editListPriming && descriptor.audio && !audioStarted[static_cast<size_t>(view.streamIndex)]) {
            const replay_detail::AudioTrackPlan* audioPlan =
                replay_detail::FindAudioPlan(audioPlans, view.streamIndex);
            if (audioPlan) {
                audioStarted[static_cast<size_t>(view.streamIndex)] = true;
                if (!audioPlan->pcm && audioPlan->frontSkipSamples > 0) {
                    packet->pts -= audioPlan->frontSkipSamples;
                    packet->dts -= audioPlan->frontSkipSamples;
                }
            }
        }
        // The plan's timestamps are in the units it reasoned about: the source time base for video, decoded samples
        // for audio. avformat_write_header() may have replaced the stream's time base since (the MP4 muxer picks a
        // timescale divisible by the frame rate, Matroska switches to its microsecond precision), and the muxer reads
        // packet timestamps in the time base it left behind. Without this rescale the clip's video is written in
        // frame ticks that the container reads as 1/15360 or 1/1000000 seconds.
        const AVRational actionTimeBase = replay_detail::ActionTimeBase(descriptor);
        const AVStream* outStream = output.context->streams[outIndex];
        if (actionTimeBase.num > 0 && actionTimeBase.den > 0 && outStream->time_base.num > 0 &&
            outStream->time_base.den > 0 && av_cmp_q(actionTimeBase, outStream->time_base) != 0) {
            av_packet_rescale_ts(packet, actionTimeBase, outStream->time_base);
        }
        if (action.kind == replay_detail::PacketActionKind::kPcmTrim) {
            if (action.leadBytes < 0 || action.leadBytes > packet->size) {
                detail = "pcm trim outside the packet";
                failed = true;
                break;
            }
            packet->data += action.leadBytes;
            packet->size -= static_cast<int>(action.leadBytes);
            if (action.keepBytes >= 0 && action.keepBytes < packet->size)
                packet->size = static_cast<int>(action.keepBytes);
        } else if (descriptor.audio) {
            // PCM is already byte-sliced above and must never carry a container discard; a stale encoder skip on any
            // written packet is cleared so the clip's own cut is the only trim that applies.
            const bool pcmTrack = replay_detail::IsPcmCodec(descriptor.codecpar);
            if (!replay_detail::SetEndSkipSideData(packet, pcmTrack ? 0 : action.tailSkipSamples)) {
                detail = "cannot signal the audio end discard";
                failed = true;
                break;
            }
        }
        const int writeResult = av_interleaved_write_frame(output.context, packet);
        if (writeResult < 0) {
            if (writeErrors == 0) {
                firstWriteError = writeResult;
                // The packet is consumed by the call, so the context has to be taken from the action.
                firstWriteErrorContext = "stream=" + std::to_string(outIndex) +
                                         " pts=" + std::to_string(action.pts) +
                                         " dts=" + std::to_string(action.dts) +
                                         " duration=" + std::to_string(action.duration) +
                                         " index=" + std::to_string(index);
                DLL_Log("[ReplayBuffer] ERROR: replay packet refused by the muxer %s error=%d",
                        firstWriteErrorContext.c_str(), writeResult);
            }
            ++writeErrors;
        }
    }

    if (failed || writeErrors > 0) {
        result.videoDegraded = result.videoDegraded || writeErrors > 0;
        std::string writeErrorDetail = "packet write errors";
        if (writeErrors > 0) {
            char errorText[AV_ERROR_MAX_STRING_SIZE] = {};
            av_strerror(firstWriteError, errorText, sizeof(errorText));
            writeErrorDetail += std::string(": ") + errorText + " (" + firstWriteErrorContext + ")";
        }
        DLL_Log("[ReplayBuffer] ERROR: replay clip write failed reason=%s write_errors=%d staging=%s",
                (failed ? detail : writeErrorDetail).c_str(), writeErrors,
                replay_detail::LogPath(staging.Path()).c_str());
        return abort(failed ? detail.c_str() : writeErrorDetail.c_str());
    }
    if (av_write_trailer(output.context) < 0 || avio_closep(&output.context->pb) < 0) {
        DLL_Log("[ReplayBuffer] ERROR: the replay clip could not be finalized");
        return abort("finalize");
    }

    result.durationUs = commonEndUs - clipStartUs;
    const std::wstring prefix = ce::capture_output::RecordingOutputPrefix(options.activeProfile, L"capture_replay");
    if (!staging.PublishToNewPath(outputDirectory, prefix, extension)) {
        // The clip is complete and playable; only its final name was taken. Keep it under the staging name rather
        // than deleting a finished save.
        const DWORD publishError = GetLastError();
        staging.Publish();
        result.saved = true;
        result.outputPath = stagingPath;
        DLL_Log("[ReplayBuffer] WARN: replay clip published under its staging name error=%lu file=%s duration_ms=%lld",
                publishError, replay_detail::LogPath(staging.Path()).c_str(),
                static_cast<long long>(result.durationUs / 1000));
        return result;
    }

    result.saved = true;
    result.outputPath = staging.Utf8Path();
    DLL_Log("[ReplayBuffer] replay_saved file=%s duration_ms=%lld video_packets=%llu audio_tracks=%zu "
            "clip_start_ms=%lld audio_degraded=%d",
            replay_detail::LogPath(staging.Path()).c_str(), static_cast<long long>(result.durationUs / 1000),
            static_cast<unsigned long long>(result.videoPackets), audioPlans.size(),
            static_cast<long long>(clipStartUs / 1000), result.audioDegraded ? 1 : 0);
    return result;
}

}  // namespace ce::mux
