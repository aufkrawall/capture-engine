#pragma once

#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <utility>

#include "audio_packet.h"

namespace ce::audio {

// The records of one capture stream between the thread that captures and the one that reads.
//
// Nothing is read before the recording's first video frame fixes where its sound begins, and preparing the encoder can
// take seconds on a busy PC. Until the first read the queue is therefore a window onto the latest sound: what falls out
// of it lies before the recording and is no loss. From the first read on everything counts, and the reader may fall
// behind by kBacklogHns before the oldest sound has to go. Records without sound (the start or end of a stream) are
// always kept.
class CapturePacketQueue {
public:
    static constexpr int64_t kLeadHns = 30'000'000;      // 3 s: a start reaches back by less than one
    static constexpr int64_t kBacklogHns = 100'000'000;  // 10 s

    struct Loss {
        uint64_t packets = 0;
        uint64_t frames = 0;
    };

    // An event to signal whenever there is something to read. Set before the first record, closed by the caller.
    void SignalOn(HANDLE ready) {
        std::lock_guard<std::mutex> lock(mutex_);
        ready_ = ready;
    }

    // Returns what the reader lost by it. Throws when there is no memory for the record; the queue is unchanged then.
    Loss Push(AudioPacket&& packet) {
        const int64_t length = LengthHns(packet);
        std::deque<AudioPacket> dropped;  // freed outside the lock
        Loss loss;
        std::lock_guard<std::mutex> lock(mutex_);
        packets_.push_back(std::move(packet));
        heldHns_ += length;
        const int64_t limit = reading_ ? kBacklogHns : kLeadHns;
        for (size_t index = 0; heldHns_ > limit && index + 1 < packets_.size();) {
            const int64_t oldest = LengthHns(packets_[index]);
            if (oldest == 0) {
                ++index;
                continue;
            }
            if (reading_) {
                ++loss.packets;
                loss.frames += Frames(packets_[index]);
            }
            heldHns_ -= oldest;
            const auto evicted = packets_.begin() + static_cast<std::ptrdiff_t>(index);
            dropped.push_back(std::move(*evicted));
            packets_.erase(evicted);
        }
        if (ready_)
            SetEvent(ready_);
        return loss;
    }

    bool Pop(AudioPacket& packet) {
        AudioPacket next;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (packets_.empty())
                return false;
            reading_ = true;
            next = std::move(packets_.front());
            packets_.pop_front();
            heldHns_ -= LengthHns(next);
            if (ready_ && !packets_.empty())
                SetEvent(ready_);
        }
        packet = std::move(next);  // what the caller still held is freed outside the lock
        return true;
    }

    // Empties the queue for a new recording and returns how many records it held.
    size_t Clear() {
        std::deque<AudioPacket> dropped;
        std::lock_guard<std::mutex> lock(mutex_);
        dropped.swap(packets_);
        heldHns_ = 0;
        reading_ = false;
        if (ready_)
            ResetEvent(ready_);
        return dropped.size();
    }

    size_t Size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return packets_.size();
    }

private:
    static size_t Frames(const AudioPacket& packet) {
        return packet.recordType == AudioPacketRecordType::Data && packet.blockAlign > 0
                   ? packet.data.size() / static_cast<size_t>(packet.blockAlign)
                   : 0;
    }
    static int64_t LengthHns(const AudioPacket& packet) {
        return packet.sampleRate > 0 ? static_cast<int64_t>(Frames(packet)) * 10'000'000 / packet.sampleRate : 0;
    }

    mutable std::mutex mutex_;
    std::deque<AudioPacket> packets_;
    int64_t heldHns_ = 0;
    bool reading_ = false;
    HANDLE ready_ = nullptr;
};

}  // namespace ce::audio
