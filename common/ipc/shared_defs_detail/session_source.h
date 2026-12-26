#pragma once

#include <atomic>
#include <cstdint>

// The session's source: the hooked game that recordings, screenshots, sensors and the overlay settings follow.

#pragma pack(push, 8)

// One attachment of a hook to the session. The number tells it from a later attachment of a process that got the same
// id from Windows, and from the same process taking the place again.
struct SourceClaim {
    uint32_t pid = 0;  // 0: no source
    uint32_t attachment = 0;

    explicit operator bool() const {
        return pid != 0;
    }
    bool operator==(const SourceClaim&) const = default;
};

class SessionSource {
public:
    SourceClaim Get() const {
        return Unpack(value_.load(std::memory_order_acquire));
    }

    // A hook of `pid` attached: it is the source from now on, whoever was before.
    SourceClaim Begin(uint32_t pid) {
        uint64_t before = value_.load(std::memory_order_acquire);
        for (;;) {
            const SourceClaim next{pid, Unpack(before).attachment + 1};
            if (value_.compare_exchange_weak(before, Pack(next), std::memory_order_acq_rel))
                return next;
        }
    }

    // Takes the place only if nobody has it.
    bool ClaimVacant(uint32_t pid) {
        uint64_t before = value_.load(std::memory_order_acquire);
        while (pid != 0 && Unpack(before).pid == 0) {
            if (value_.compare_exchange_weak(before, Pack({pid, Unpack(before).attachment + 1}),
                                             std::memory_order_acq_rel)) {
                return true;
            }
        }
        return false;
    }

    // `pid` gives the place up; another process that has taken it since keeps it.
    bool Release(uint32_t pid) {
        uint64_t before = value_.load(std::memory_order_acquire);
        while (pid != 0 && Unpack(before).pid == pid) {
            if (value_.compare_exchange_weak(before, Pack({0, Unpack(before).attachment}), std::memory_order_acq_rel))
                return true;
        }
        return false;
    }

    // Empties the place after exactly this attachment. False when the next game has it already.
    bool Retire(const SourceClaim& ended) {
        uint64_t expected = Pack(ended);
        return ended.pid != 0 &&
               value_.compare_exchange_strong(expected, Pack({0, ended.attachment}), std::memory_order_acq_rel);
    }

private:
    static uint64_t Pack(const SourceClaim& claim) {
        return (static_cast<uint64_t>(claim.pid) << 32) | claim.attachment;
    }
    static SourceClaim Unpack(uint64_t value) {
        return {static_cast<uint32_t>(value >> 32), static_cast<uint32_t>(value)};
    }

    std::atomic<uint64_t> value_{0};
};

#pragma pack(pop)
