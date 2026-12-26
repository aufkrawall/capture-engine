#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

// What the hooked games present, one entry per process: this layout outlives games, and two of them can run at once.
// A game reports for itself, so it neither inherits the answer of the one before nor loses its own to another one.

#pragma pack(push, 8)

enum class PresentedColor : uint32_t {
    NotReported = 0,  // nothing in this process knows (Direct3D 9, OpenGL, DirectDraw): SDR
    Sdr = 1,
    Hdr = 2,
    // It presents pixels that can be SDR or HDR, and CE did not see the game say which (an R10G10B10A2 swapchain
    // that was presenting before CE attached). Read as SDR where one of the two is needed.
    Undeclared = 3,
    // Linear scRGB because that is what Windows takes FP16 pixels for when the game declares nothing: an HDR display
    // shows them as HDR, an SDR display cuts them off at white.
    UndeclaredScRgb = 4,
};

// Whether a game's picture is HDR on the display it is shown on.
inline bool PresentsHdrOn(PresentedColor color, bool displayIsHdr) {
    return color == PresentedColor::Hdr || (color == PresentedColor::UndeclaredScRgb && displayIsHdr);
}

// Whether frames taken from the process itself may be HDR without saying so. An SDR display settles it: what it shows
// is SDR either way.
inline bool InjectColorsAreUnknown(PresentedColor color, bool displayIsHdr) {
    return color == PresentedColor::Undeclared && displayIsHdr;
}

inline const char* PresentedColorName(PresentedColor color) {
    switch (color) {
        case PresentedColor::Sdr:
            return "sdr";
        case PresentedColor::Hdr:
            return "hdr";
        case PresentedColor::Undeclared:
            return "undeclared";
        case PresentedColor::UndeclaredScRgb:
            return "undeclared-scrgb";
        case PresentedColor::NotReported:
        default:
            return "not-reported";
    }
}

class PresentedColorReports {
public:
    // More than the games that run at once: the host withdraws those of ended processes (RetireEnded).
    static constexpr size_t kProcesses = 8;

    PresentedColor Of(uint32_t pid) const {
        if (pid != 0) {
            for (const auto& entry : entries_) {
                const uint64_t value = entry.load(std::memory_order_acquire);
                if (PidOf(value) == pid)
                    return static_cast<PresentedColor>(static_cast<uint32_t>(value));
            }
        }
        return PresentedColor::NotReported;
    }

    // Called with every Present: an unchanged answer writes nothing. False when all entries belong to others.
    bool Report(uint32_t pid, PresentedColor color) {
        if (pid == 0)
            return false;
        const uint64_t report = (static_cast<uint64_t>(pid) << 32) | static_cast<uint32_t>(color);
        for (auto& entry : entries_) {
            uint64_t value = entry.load(std::memory_order_acquire);
            while (PidOf(value) == pid) {
                if (value == report || entry.compare_exchange_weak(value, report, std::memory_order_acq_rel))
                    return true;
            }
        }
        for (auto& entry : entries_) {
            uint64_t vacant = 0;
            if (entry.compare_exchange_strong(vacant, report, std::memory_order_acq_rel) || PidOf(vacant) == pid)
                return true;
        }
        return false;
    }

    // Two threads of one process can have entered it twice at first; the later entry is never read.
    void Withdraw(uint32_t pid) {
        for (auto& entry : entries_) {
            uint64_t value = entry.load(std::memory_order_acquire);
            while (pid != 0 && PidOf(value) == pid) {
                if (entry.compare_exchange_weak(value, 0, std::memory_order_acq_rel))
                    break;
            }
        }
    }

    // Windows hands process ids out again, so the report of an ended process would become that of a later one.
    template <typename IsAlive>
    void RetireEnded(IsAlive&& isAlive) {
        for (const auto& entry : entries_) {
            const uint32_t pid = PidOf(entry.load(std::memory_order_acquire));
            if (pid != 0 && !isAlive(pid))
                Withdraw(pid);
        }
    }

    void CopyFrom(const PresentedColorReports& other) {
        for (size_t i = 0; i < kProcesses; ++i)
            entries_[i].store(other.entries_[i].load(std::memory_order_acquire), std::memory_order_release);
    }

private:
    static uint32_t PidOf(uint64_t entry) {
        return static_cast<uint32_t>(entry >> 32);
    }

    std::atomic<uint64_t> entries_[kProcesses]{};  // process id << 32 | PresentedColor; 0: vacant
};

#pragma pack(pop)
