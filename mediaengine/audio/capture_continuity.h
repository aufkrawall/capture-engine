#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>

namespace ce::audio {

// Finds sound that never arrived in a stream that is polled, and who lost it. Process loopback hands out a packet every
// 10 ms without flagging one that is missing; only the time stamps show it. Windows keeps packets for a reader that is
// late, so a reader can only have missed sound itself when it left the stream alone for longer than what is missing.
class CaptureContinuity {
public:
    struct Loss {
        int64_t missingHns = 0;
        int64_t unreadHns = 0;  // how long the stream had not been looked at before the packet after the hole
        bool readerLate = false;
    };
    struct Statistics {
        uint32_t losses = 0;
        uint32_t readerLate = 0;
        int64_t missingHns = 0;
        int64_t longestUnreadHns = 0;
    };

    // Longer than this is a program that played nothing for a while.
    static constexpr int64_t kPauseHns = 5'000'000;

    // Another stream: its first packet follows nothing.
    void Restart() {
        expectedHns_ = 0;
        lookedHns_ = 0;
        unreadHns_ = 0;
    }

    // The reader asks whether there is something, before it takes what there is.
    void Look(int64_t nowHns) {
        const int64_t unread = lookedHns_ != 0 ? nowHns - lookedHns_ : 0;
        unreadHns_ = taken_ ? unread : std::max(unreadHns_, unread);
        stats_.longestUnreadHns = std::max(stats_.longestUnreadHns, unread);
        lookedHns_ = nowHns;
        taken_ = false;
    }

    std::optional<Loss> Take(int64_t stampHns, int64_t lengthHns) {
        const int64_t missing = expectedHns_ != 0 ? stampHns - expectedHns_ : 0;
        expectedHns_ = stampHns + lengthHns;
        taken_ = true;
        if (missing <= lengthHns / 2 || missing > kPauseHns)
            return std::nullopt;
        const Loss loss{missing, unreadHns_, unreadHns_ >= missing + lengthHns};
        ++stats_.losses;
        stats_.readerLate += loss.readerLate ? 1 : 0;
        stats_.missingHns += missing;
        return loss;
    }

    const Statistics& Stats() const {
        return stats_;
    }

private:
    int64_t expectedHns_ = 0;
    int64_t lookedHns_ = 0;
    int64_t unreadHns_ = 0;
    bool taken_ = false;
    Statistics stats_;
};

}  // namespace ce::audio
