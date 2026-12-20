#pragma once

// Muxer options that bound what an abrupt end loses (a crash of the media helper, or of the client process that runs
// the media role on a thread; libcengine 11, part 3). Everything written before the crash stays playable and is
// repaired by the recording recovery (recording_recovery.h).
//
// Matroska: FFmpeg buffers the open cluster in memory and writes it when the cluster closes (default limits 5 s /
// 5 MiB), so a crash lost up to five seconds. Clusters of at most one second cost a few bytes each.
//
// MP4/MOV ([Output] mp4_mode, common/config/mp4_mode.h): a regular file gets its only index at the end, which a crash
// never writes. The two other modes write fragments of a quarter of a second. FFmpeg collects a fragment in memory and
// writes it in one go, and the writer thread waits for that: a whole second is 15-25 MB at recording bitrates, which
// kept a network drive busy for over a second. A quarter is about what a Matroska cluster holds (5 MiB).
// FFmpeg's own size limit (frag_size) must not be used for this: it can also end a fragment on a packet whose track has
// none in it yet, and then gives that packet the decode time of the one after it (seen with n9.1).
// - hybrid: at stop the muxer appends the full index and then turns the fragments into one media box by patching the
//   size in front of them. Media data is never rewritten, and until that last write the fragments stay readable.
//   default_base_moof is left out on purpose: it would give the finished file the brand iso5 instead of isom.
// - fragmented: no such index. The edit list is written up front, so the file cannot state its exact end and its audio
//   may end up to one audio frame after the video.
// Both need delay_moov: it keeps the priming edit list (A/V sync). The muxer then writes nothing until every track has
// a packet, which FirstFragmentWatch reports.

#include <cstdint>
#include <cstring>

#include "common/config/mp4_mode.h"

extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
}

namespace ce::media {

using ce::config::Mp4Mode;

inline constexpr int kCrashSafeClusterMs = 1000;
inline constexpr int64_t kCrashSafeFragmentUs = 250000;
inline constexpr const char* kHybridMp4Flags = "+hybrid_fragmented+frag_keyframe+delay_moov";
inline constexpr const char* kFragmentedMp4Flags = "+frag_keyframe+empty_moov+default_base_moof+delay_moov";

inline bool IsMp4FamilyMuxer(const AVFormatContext* formatContext) {
    if (!formatContext || !formatContext->oformat || !formatContext->oformat->name)
        return false;
    const char* name = formatContext->oformat->name;
    return std::strcmp(name, "mp4") == 0 || std::strcmp(name, "mov") == 0;
}

// Whether this muxer writes fragments while it runs.
inline bool WritesMp4Fragments(const AVFormatContext* formatContext, Mp4Mode mode) {
    return mode != Mp4Mode::kRegular && IsMp4FamilyMuxer(formatContext);
}

// Applies the options for this muxer before the header is written. Returns false only when an option the muxer
// should accept was refused; other muxers (flv for live output) are left alone, and only mp4 and mov read `mode`.
inline bool ApplyCrashSafeMuxing(AVFormatContext* formatContext, Mp4Mode mode = ce::config::kDefaultMp4Mode) {
    if (!formatContext || !formatContext->oformat || !formatContext->priv_data)
        return true;
    if (formatContext->oformat->name && std::strstr(formatContext->oformat->name, "matroska") != nullptr)
        return av_opt_set_int(formatContext->priv_data, "cluster_time_limit", kCrashSafeClusterMs, 0) >= 0;
    if (WritesMp4Fragments(formatContext, mode)) {
        const char* flags = mode == Mp4Mode::kHybrid ? kHybridMp4Flags : kFragmentedMp4Flags;
        return av_opt_set(formatContext->priv_data, "movflags", flags, 0) >= 0 &&
               av_opt_set_int(formatContext->priv_data, "frag_duration", kCrashSafeFragmentUs, 0) >= 0;
    }
    return true;
}

// Reports, once, that the first fragment of an mp4/mov recording has been written: from then on an interruption can be
// repaired. While a track has no packet the muxer keeps the whole recording in memory instead, so a fragment that does
// not come is worth a warning.
class FirstFragmentWatch {
public:
    enum class Event { kNone, kWritten, kLate };

    static constexpr uint64_t kLateAfterMs = 10000;

    // `headerEnd` is the output position after the header; a muxer without fragments leaves the watch disarmed.
    void Arm(bool writesFragments, int64_t headerEnd, uint64_t nowMs) {
        waiting_ = writesFragments;
        lateReported_ = false;
        headerEnd_ = headerEnd;
        armedMs_ = nowMs;
    }

    Event Observe(int64_t position, uint64_t nowMs) {
        if (!waiting_)
            return Event::kNone;
        if (position > headerEnd_) {
            waiting_ = false;
            return Event::kWritten;
        }
        if (lateReported_ || nowMs - armedMs_ < kLateAfterMs)
            return Event::kNone;
        lateReported_ = true;
        return Event::kLate;
    }

    uint64_t ElapsedMs(uint64_t nowMs) const { return nowMs - armedMs_; }
    bool Waiting() const { return waiting_; }

private:
    bool waiting_ = false;
    bool lateReported_ = false;
    int64_t headerEnd_ = 0;
    uint64_t armedMs_ = 0;
};

}  // namespace ce::media
