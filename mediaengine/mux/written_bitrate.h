// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>

namespace ce::mux {

// What a recording's video track really took up against what the encoder was
// asked for. File properties count the audio tracks and the container too, so
// a report of "10% over the limit" cannot be judged without this.
//
// SetTarget belongs to the thread that opens the encoder, before the first
// packet; the rest to the thread that writes.
class WrittenBitrateMeter {
public:
    // The rates the opened encoder works with, 0 = none (constant quality or
    // quantizer, and a maximum the encoder chose itself).
    void SetTarget(int64_t bitRate, int64_t maxRate) {
        targetBps_ = std::max<int64_t>(0, bitRate);
        maxBps_ = std::max<int64_t>(0, maxRate);
    }

    // Forgets what was written; the target stays.
    void ResetWritten() {
        bytes_ = 0;
        second_ = 0;
        secondBytes_ = 0;
        peakBytes_ = 0;
        peakSecond_ = 0;
    }

    // One packet the muxer took, at its time in the recording. Packets come in
    // decode order: one that steps back over a second's boundary (B-frames)
    // counts for the second that is open.
    void Observe(int64_t startUs, uint64_t bytes) {
        bytes_ += bytes;
        const int64_t second = std::max<int64_t>(0, startUs) / 1000000;
        if (second > second_) {
            second_ = second;
            secondBytes_ = 0;
        }
        secondBytes_ += bytes;
        if (secondBytes_ > peakBytes_) {
            peakBytes_ = secondBytes_;
            peakSecond_ = second_;
        }
    }

    uint64_t Bytes() const {
        return bytes_;
    }
    int64_t AverageBps(int64_t durationUs) const {
        return durationUs > 0 ? static_cast<int64_t>(static_cast<double>(bytes_) * 8e6 /
                                                      static_cast<double>(durationUs))
                              : 0;
    }
    // The most any whole second of the recording took.
    int64_t PeakSecondBps() const {
        return static_cast<int64_t>(peakBytes_ * 8);
    }

    // "achieved=88.00Mbps target=80.00Mbps(+10.0%) max=80.00Mbps
    //  peak1s=96.00Mbps(+20.0% of max)@12s bytes=... dur=20.0s", for the log.
    std::string Describe(int64_t durationUs) const {
        const int64_t average = AverageBps(durationUs);
        std::string out = "achieved=" + Mbps(average);
        out += " target=" + (targetBps_ > 0 ? Mbps(targetBps_) + "(" + Deviation(average, targetBps_) + ")" : "none");
        out += " max=" + (maxBps_ > 0 ? Mbps(maxBps_) : std::string("encoder"));
        out += " peak1s=" + Mbps(PeakSecondBps());
        if (maxBps_ > 0)
            out += "(" + Deviation(PeakSecondBps(), maxBps_) + " of max)";
        char tail[96] = {};
        std::snprintf(tail, sizeof(tail), "@%llds bytes=%llu dur=%.1fs", static_cast<long long>(peakSecond_),
                      static_cast<unsigned long long>(bytes_), static_cast<double>(durationUs) / 1e6);
        return out + tail;
    }

private:
    static std::string Mbps(int64_t bps) {
        char text[40] = {};
        std::snprintf(text, sizeof(text), "%.2fMbps", static_cast<double>(bps) / 1e6);
        return text;
    }
    static std::string Deviation(int64_t value, int64_t reference) {
        char text[40] = {};
        std::snprintf(text, sizeof(text), "%+.1f%%",
                      (static_cast<double>(value) / static_cast<double>(reference) - 1.0) * 100.0);
        return text;
    }

    int64_t targetBps_ = 0;
    int64_t maxBps_ = 0;
    uint64_t bytes_ = 0;
    int64_t second_ = 0;
    uint64_t secondBytes_ = 0;
    uint64_t peakBytes_ = 0;
    int64_t peakSecond_ = 0;
};

}  // namespace ce::mux
