#pragma once

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string_view>

#include "common/logging/log_ring_wakeup.h"

namespace ce::logging {

// The log lines of a hooked game, handed to Capture Engine's logger service in shared memory. A producer is a thread of
// the game, often the one that draws, so it never waits and never touches a file; the service writes them.
//
// A record is "[file] text". One that does not fit a slot takes several in a row, reserved together: its first slot
// begins with '{' and the number of slots ('0' + n) instead of '[', the others continue the text.

enum class LogRingPush { Published, Full, TooLarge };

// How many slots one record may take: up to eight, and never more than a quarter of the ring.
template <class Ring>
constexpr uint32_t MaxSlotsPerLogRecord() {
    return Ring::SLOT_COUNT / 4 < 1 ? 1 : Ring::SLOT_COUNT / 4 < 8 ? Ring::SLOT_COUNT / 4 : 8;
}

// What a consumer's buffer must hold: the longest record and its terminator.
template <class Ring>
constexpr size_t LogRecordCapacity() {
    return static_cast<size_t>(MaxSlotsPerLogRecord<Ring>()) * Ring::SLOT_SIZE;
}

template <class Ring>
bool TryReserveLogSlot(Ring& ring, uint32_t& index, uint32_t slots = 1) {
    static_assert(Ring::SLOT_COUNT > 0 && (Ring::SLOT_COUNT & (Ring::SLOT_COUNT - 1)) == 0,
                  "Power-of-two slots preserve indexing when the 32-bit cursor wraps");
    for (;;) {
        // Read the released consumer cursor before taking a fresh producer
        // snapshot. Reusing an old CAS value can put read ahead of write and
        // turn unsigned subtraction into a false full-ring verdict.
        const uint32_t read = ring.readIndex.load(std::memory_order_acquire);
        uint32_t write = ring.writeIndex.load(std::memory_order_relaxed);
        if (slots > Ring::SLOT_COUNT || static_cast<uint32_t>(write - read) > Ring::SLOT_COUNT - slots)
            return false;
        if (ring.writeIndex.compare_exchange_weak(write, write + slots, std::memory_order_acq_rel,
                                                  std::memory_order_relaxed)) {
            index = write;
            return true;
        }
    }
}

// Whether somebody takes records out of this ring: it has happened before. A record that must not be lost with a host
// that never drains goes to the file directly until then.
template <class Ring>
bool HasLogConsumer(const Ring& ring) {
    return ring.readIndex.load(std::memory_order_acquire) != 0;
}

template <class Ring>
LogRingPush TryPushLogRecord(Ring& ring, std::string_view filename, std::string_view message) {
    static_assert(Ring::SLOT_SIZE >= 8);
    constexpr size_t kText = Ring::SLOT_SIZE - 1;  // every slot ends its text with a terminator
    // "[file] " for one slot, "{nfile] " for several.
    const bool single = filename.size() + 3 <= kText && message.size() <= kText - 3 - filename.size();
    uint32_t slots = 1;
    if (!single) {
        if (filename.size() + 4 > kText)
            return LogRingPush::TooLarge;
        const size_t first = kText - 4 - filename.size();
        const size_t rest = message.size() > first ? message.size() - first : 0;
        const size_t needed = 1 + (rest + kText - 1) / kText;
        if (needed > MaxSlotsPerLogRecord<Ring>() || needed < 2)
            return LogRingPush::TooLarge;
        slots = static_cast<uint32_t>(needed);
    }
    uint32_t index = 0;
    if (!TryReserveLogSlot(ring, index, slots)) {
        ring.overflowCount.fetch_add(1, std::memory_order_relaxed);
        return LogRingPush::Full;
    }
    for (uint32_t part = 0; part < slots; ++part) {
        char* const begin = ring.buffer[(index + part) % Ring::SLOT_COUNT];
        char* output = begin;
        if (part == 0) {
            *output++ = single ? '[' : '{';
            if (!single)
                *output++ = static_cast<char>('0' + slots);
            if (!filename.empty())
                std::memcpy(output, filename.data(), filename.size());
            output += filename.size();
            *output++ = ']';
            *output++ = ' ';
        }
        const size_t room = kText - static_cast<size_t>(output - begin);
        const size_t count = message.size() < room ? message.size() : room;
        if (count > 0)
            std::memcpy(output, message.data(), count);
        output[count] = '\0';
        message.remove_prefix(count);
        ring.committed[(index + part) % Ring::SLOT_COUNT].store(1, std::memory_order_release);
    }
    // Signal every commit, including one behind a reserved head: only waking on empty->nonempty can strand
    // the consumer after it observes an uncommitted earlier slot. The event retains wakeups before the wait.
    NotifyLogConsumer();
    return LogRingPush::Published;
}

// Takes the next record out as "[file] text"; false while there is none or its producer is still writing.
template <class Ring, size_t Size>
bool TryPopLogRecord(Ring& ring, uint32_t& read, char (&record)[Size]) {
    static_assert(Ring::SLOT_COUNT > 0 && (Ring::SLOT_COUNT & (Ring::SLOT_COUNT - 1)) == 0);
    static_assert(Size >= LogRecordCapacity<Ring>());
    const uint32_t write = ring.writeIndex.load(std::memory_order_acquire);
    if (read == write)
        return false;
    if (!ring.committed[read % Ring::SLOT_COUNT].load(std::memory_order_acquire))
        return false;
    const char* const head = ring.buffer[read % Ring::SLOT_COUNT];
    const uint32_t announced = head[0] == '{' ? static_cast<uint32_t>(static_cast<unsigned char>(head[1]) - '0') : 1;
    const bool several = announced >= 2 && announced <= MaxSlotsPerLogRecord<Ring>();
    const uint32_t slots = several ? announced : 1;
    if (static_cast<uint32_t>(write - read) < slots)
        return false;
    for (uint32_t part = 1; part < slots; ++part) {
        if (!ring.committed[(read + part) % Ring::SLOT_COUNT].load(std::memory_order_acquire))
            return false;
    }
    size_t length = 0;
    for (uint32_t part = 0; part < slots; ++part) {
        const char* const text = ring.buffer[(read + part) % Ring::SLOT_COUNT];
        const size_t skip = several && part == 0 ? 2 : 0;
        if (skip > 0)
            record[length++] = '[';
        size_t count = skip;
        while (count < Ring::SLOT_SIZE - 1 && text[count] != '\0')
            ++count;
        std::memcpy(record + length, text + skip, count - skip);
        length += count - skip;
    }
    record[length] = '\0';
    for (uint32_t part = 0; part < slots; ++part)
        ring.committed[(read + part) % Ring::SLOT_COUNT].store(0, std::memory_order_release);
    read += slots;
    ring.readIndex.store(read, std::memory_order_release);
    return true;
}

}  // namespace ce::logging
