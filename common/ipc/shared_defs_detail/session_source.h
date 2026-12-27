#pragma once

#include <atomic>
#include <cstdint>

#include "presented_color_reports.h"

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

    // `pid` is the source from now on, whoever was before.
    SourceClaim Begin(uint32_t pid) {
        uint64_t before = value_.load(std::memory_order_acquire);
        while (!value_.compare_exchange_weak(before, Pack(After(before, pid)), std::memory_order_acq_rel)) {
        }
        return After(before, pid);
    }

    // The same, but not over another process that is held.
    bool BeginUnlessHeld(uint32_t pid) {
        uint64_t before = value_.load(std::memory_order_acquire);
        do {
            if ((before & kHeld) != 0 && Unpack(before).pid != pid)
                return false;
        } while (!value_.compare_exchange_weak(before, Pack(After(before, pid)), std::memory_order_acq_rel));
        return true;
    }

    // Holds exactly this attachment until it gives the place up or LetGo(). False when it is not the source any more: who
    // was going to use it as that must not.
    bool Hold(const SourceClaim& source) {
        uint64_t before = value_.load(std::memory_order_acquire);
        while (source && Unpack(before) == source) {
            if ((before & kHeld) != 0 ||
                value_.compare_exchange_weak(before, before | kHeld, std::memory_order_acq_rel))
                return true;
        }
        return false;
    }
    void LetGo() {
        value_.fetch_and(~kHeld, std::memory_order_acq_rel);
    }

    // Takes the place only if nobody has it.
    bool ClaimVacant(uint32_t pid) {
        uint64_t before = value_.load(std::memory_order_acquire);
        while (pid != 0 && Unpack(before).pid == 0) {
            if (value_.compare_exchange_weak(before, Pack(After(before, pid)), std::memory_order_acq_rel))
                return true;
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
        uint64_t before = value_.load(std::memory_order_acquire);
        while (ended.pid != 0 && Unpack(before) == ended) {
            if (value_.compare_exchange_weak(before, Pack({0, ended.attachment}), std::memory_order_acq_rel))
                return true;
        }
        return false;
    }

private:
    static constexpr uint64_t kHeld = 1u << 31;  // the attachment's highest bit, which counting does not reach

    static SourceClaim After(uint64_t before, uint32_t pid) {
        return {pid, (Unpack(before).attachment + 1) & ~static_cast<uint32_t>(kHeld)};
    }
    static uint64_t Pack(const SourceClaim& claim) {
        return (static_cast<uint64_t>(claim.pid) << 32) | claim.attachment;
    }
    static SourceClaim Unpack(uint64_t value) {
        return {static_cast<uint32_t>(value >> 32), static_cast<uint32_t>(value & ~kHeld)};
    }

    std::atomic<uint64_t> value_{0};
};

#pragma pack(pop)

// What the session's source presents, read at one point in time: no part of it belongs to another game.
struct SourcePresentation {
    SourceClaim source;
    uint32_t rendererPid = 0;  // the process that presents for it: itself, or its split renderer
    PresentedColor color = PresentedColor::NotReported;
    uint32_t window = 0;  // the window it presents in; 0: not reported (Direct3D 9, OpenGL, DirectDraw)
};
