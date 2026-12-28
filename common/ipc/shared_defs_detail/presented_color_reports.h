#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

// What the hooked games present, in which window and how large, one entry per process: this layout outlives games, and two
// of them can run at once. A game reports for itself, so it neither inherits the answer of the one before nor loses its own to
// another one.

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

// Who saw what a process presents. A game translated to Vulkan is seen by both, and so is a Vulkan game whose driver
// presents through DXGI.
enum class PresentedColorObserver : uint32_t {
    kDxgi = 0,    // what the game declared to its DXGI swapchain, as far as Capture Engine saw it
    kVulkan = 1,  // what its Vulkan swapchain was created with
};

// What a swapchain presents that both of them saw. A Vulkan swapchain is what reaches the display and its colour space is
// never in doubt, so it decides while there is one. DXGI adds one thing: FP16 pixels the game declared nothing about,
// which the translation passes on as if it had.
inline PresentedColor SettlePresentedColor(PresentedColor dxgi, PresentedColor vulkan) {
    const bool vulkanKnows = vulkan == PresentedColor::Sdr || vulkan == PresentedColor::Hdr;
    if (!vulkanKnows)
        return dxgi != PresentedColor::NotReported ? dxgi : vulkan;
    return vulkan == PresentedColor::Hdr && dxgi == PresentedColor::UndeclaredScRgb ? dxgi : vulkan;
}

// One swapchain as an observer sees it.
struct PresentedSwapchain {
    PresentedColor color = PresentedColor::NotReported;
    uint32_t window = 0;  // handles of windows have 32 significant bits, in 64-bit processes as well; 0: it names none
    uint64_t pixels = 0;  // how large its picture is
};

class PresentedColorReports {
public:
    // More than the games that run at once: the host withdraws those of ended processes (RetireEnded).
    static constexpr size_t kProcesses = 16;

    // The swapchain one observer reported for `pid`. Its parts belong together: they are one 64-bit value, so nobody reads
    // the window of a new swapchain with the colour of the one before. The size is that to the nearest 4096 pixels below, and
    // 4096 for a smaller one: 0 is a size nobody knows.
    PresentedSwapchain Of(uint32_t pid, PresentedColorObserver observer) const {
        for (const Entry& entry : entries_) {
            const uint64_t owner = entry.owner.load(std::memory_order_acquire);
            if (pid != 0 && PidOf(owner) == pid) {
                const uint64_t seen = entry.seen[IndexOf(observer)].load(std::memory_order_acquire);
                return TagOf(seen) == TagOfOwner(owner) ? Unpack(seen) : PresentedSwapchain{};
            }
        }
        return {};
    }

    // The game's picture. Both observers see the same one where a game is translated to Vulkan or a driver presents
    // Vulkan through DXGI. In two windows they see two, and the larger one is the game's.
    PresentedSwapchain PictureOf(uint32_t pid) const {
        return PictureOf(Of(pid, PresentedColorObserver::kDxgi), Of(pid, PresentedColorObserver::kVulkan));
    }
    static PresentedSwapchain PictureOf(const PresentedSwapchain& dxgi, const PresentedSwapchain& vulkan) {
        if (dxgi.color == PresentedColor::NotReported || vulkan.color == PresentedColor::NotReported)
            return dxgi.color != PresentedColor::NotReported ? dxgi : vulkan;
        if (CanBeSameSwapchain(dxgi, vulkan)) {
            return {SettlePresentedColor(dxgi.color, vulkan.color), vulkan.window != 0 ? vulkan.window : dxgi.window,
                    vulkan.pixels};
        }
        return dxgi.pixels > vulkan.pixels ? dxgi : vulkan;
    }
    PresentedColor Of(uint32_t pid) const {
        return PictureOf(pid).color;
    }
    // The window the process presents in.
    uint32_t WindowOf(uint32_t pid) const {
        return PictureOf(pid).window;
    }
    // What a frame shows whose own swapchain in `window` presents `color`, as `observer` sees it. The other observer adds
    // to that only what it saw of the same swapchain.
    PresentedColor FrameColor(uint32_t pid, PresentedColor color, PresentedColorObserver observer, uint32_t window,
                              uint64_t pixels = 0) const {
        const bool isVulkan = observer == PresentedColorObserver::kVulkan;
        const PresentedSwapchain other =
            Of(pid, isVulkan ? PresentedColorObserver::kDxgi : PresentedColorObserver::kVulkan);
        const PresentedSwapchain own{color, window, pixels};
        if (!(isVulkan ? CanBeSameSwapchain(other, own) : CanBeSameSwapchain(own, other)))
            return color;
        if (isVulkan)
            return SettlePresentedColor(other.color, color);
        // DXGI knows what the game declared to it. Only what it left open is asked of the Vulkan swapchain behind it.
        return color == PresentedColor::Undeclared ? SettlePresentedColor(color, other.color) : color;
    }

    // Whether two pictures are known to be equally large, as far as a report can say.
    static bool SameKnownSize(uint64_t onePixels, uint64_t otherPixels) {
        return onePixels != 0 && PackedSize(onePixels) == PackedSize(otherPixels);
    }

    // Called with every Present: an unchanged answer writes nothing. False when all entries belong to others.
    bool Report(uint32_t pid, const PresentedSwapchain& swapchain,
                PresentedColorObserver observer = PresentedColorObserver::kDxgi) {
        return Write(pid, swapchain, observer, true);
    }

    // The process ended or its hook stopped speaking for it.
    void Withdraw(uint32_t pid) {
        // Two threads of one process can have entered it twice at first; the later entry is never read.
        for (Entry& entry : entries_) {
            uint64_t owner = entry.owner.load(std::memory_order_acquire);
            if (pid != 0 && PidOf(owner) == pid)
                entry.Vacate(owner);
        }
    }
    // One observer sees no swapchain of the process any more.
    void Withdraw(uint32_t pid, PresentedColorObserver observer) {
        Write(pid, {}, observer, false);
    }

    // Windows hands process ids out again, so the report of an ended process would become that of a later one. Only what
    // was there when the process was found to have ended goes.
    template <typename IsAlive>
    void RetireEnded(IsAlive&& isAlive) {
        for (Entry& entry : entries_) {
            const uint64_t owner = entry.owner.load(std::memory_order_acquire);
            if (PidOf(owner) != 0 && !isAlive(PidOf(owner)))
                entry.Vacate(owner);
        }
    }

    void CopyFrom(const PresentedColorReports& other) {
        for (size_t i = 0; i < kProcesses; ++i) {
            for (size_t observer = 0; observer < kObservers; ++observer)
                entries_[i].seen[observer].store(other.entries_[i].seen[observer].load(std::memory_order_acquire),
                                                 std::memory_order_release);
            entries_[i].owner.store(other.entries_[i].owner.load(std::memory_order_acquire), std::memory_order_release);
        }
    }

private:
    static constexpr size_t kObservers = 2;

    struct Entry {
        // Process id << 32 | how often the entry has been taken. The number's low byte marks what this owner has written,
        // so nobody takes the values of an earlier one for its own, whenever they were written.
        std::atomic<uint64_t> owner{0};
        std::atomic<uint64_t> seen[kObservers]{};  // window << 32 | size << 16 | colour << 8 | mark of the owner

        void Vacate(uint64_t expected) {
            if (owner.compare_exchange_strong(expected, static_cast<uint32_t>(expected), std::memory_order_acq_rel)) {
                for (auto& value : seen) {
                    uint64_t before = value.load(std::memory_order_acquire);
                    while (TagOf(before) == TagOfOwner(expected) &&
                           !value.compare_exchange_weak(before, 0, std::memory_order_acq_rel)) {
                    }
                }
            }
        }
    };

    bool Write(uint32_t pid, const PresentedSwapchain& swapchain, PresentedColorObserver observer, bool enter) {
        while (pid != 0) {
            Entry* entry = nullptr;
            uint64_t owner = 0;
            if (!Find(pid, entry, owner)) {
                if (!enter)
                    return false;
                if (!Enter(pid, entry, owner))
                    return false;
            }
            const uint64_t next = Pack(swapchain, TagOfOwner(owner));
            auto& seen = entry->seen[IndexOf(observer)];
            uint64_t before = seen.load(std::memory_order_acquire);
            // Withdrawn meanwhile, and perhaps another process's by now: then it is that one's to write.
            while (entry->owner.load(std::memory_order_acquire) == owner) {
                if (before == next || seen.compare_exchange_weak(before, next, std::memory_order_acq_rel))
                    return true;
            }
        }
        return false;
    }

    bool Find(uint32_t pid, Entry*& found, uint64_t& owner) {
        for (Entry& entry : entries_) {
            owner = entry.owner.load(std::memory_order_acquire);
            if (PidOf(owner) == pid) {
                found = &entry;
                return true;
            }
        }
        return false;
    }
    bool Enter(uint32_t pid, Entry*& entered, uint64_t& owner) {
        for (Entry& entry : entries_) {
            uint64_t before = entry.owner.load(std::memory_order_acquire);
            while (PidOf(before) == 0) {
                owner = (static_cast<uint64_t>(pid) << 32) | static_cast<uint32_t>(before + 1);
                if (entry.owner.compare_exchange_weak(before, owner, std::memory_order_acq_rel)) {
                    entered = &entry;
                    return true;
                }
            }
            if (PidOf(before) == pid) {  // another thread of the process was first
                entered = &entry;
                owner = before;
                return true;
            }
        }
        return false;
    }

    // A swapchain for composition names no window. When either side leaves the window unknown, require matching
    // known sizes so an unrelated small composition swapchain cannot merge with the main picture.
    static bool CanBeSameSwapchain(const PresentedSwapchain& dxgi, const PresentedSwapchain& vulkan) {
        if (dxgi.window == 0 || vulkan.window == 0)
            return SameKnownSize(dxgi.pixels, vulkan.pixels);
        if (dxgi.window != vulkan.window)
            return false;
        // In one window the size alone does not tell: a translation scales a smaller back buffer to the window, and that is
        // one picture with two sizes. It passes the colours on, though. With other colours as well they are two, such as a
        // video beside the game's picture.
        return dxgi.pixels == 0 || vulkan.pixels == 0 || SameKnownSize(dxgi.pixels, vulkan.pixels) ||
               !ColorsContradict(dxgi.color, vulkan.color);
    }

    // Whether no translation makes the one of the other. FP16 pixels nobody declared are SDR on an SDR display, but then
    // that display decides about them as well, so the larger picture's answer is right in either case.
    static bool ColorsContradict(PresentedColor dxgi, PresentedColor vulkan) {
        return (dxgi == PresentedColor::Sdr && vulkan == PresentedColor::Hdr) ||
               (vulkan == PresentedColor::Sdr &&
                (dxgi == PresentedColor::Hdr || dxgi == PresentedColor::UndeclaredScRgb));
    }

    static size_t IndexOf(PresentedColorObserver observer) {
        return static_cast<size_t>(observer);
    }
    static uint32_t PidOf(uint64_t owner) {
        return static_cast<uint32_t>(owner >> 32);
    }
    static uint8_t TagOfOwner(uint64_t owner) {
        return static_cast<uint8_t>(owner);
    }
    static uint8_t TagOf(uint64_t seen) {
        return static_cast<uint8_t>(seen);
    }
    static constexpr uint32_t kSizeShift = 12;
    static uint64_t PackedSize(uint64_t pixels) {
        const uint64_t size = pixels >> kSizeShift;
        if (size == 0)
            return pixels != 0 ? 1 : 0;
        return size < 0xFFFF ? size : 0xFFFF;
    }
    static uint64_t Pack(const PresentedSwapchain& swapchain, uint8_t tag) {
        return (static_cast<uint64_t>(swapchain.window) << 32) | (PackedSize(swapchain.pixels) << 16) |
               (static_cast<uint64_t>(static_cast<uint8_t>(swapchain.color)) << 8) | tag;
    }
    static PresentedSwapchain Unpack(uint64_t seen) {
        return {static_cast<PresentedColor>(static_cast<uint8_t>(seen >> 8)), static_cast<uint32_t>(seen >> 32),
                ((seen >> 16) & 0xFFFF) << kSizeShift};
    }

    Entry entries_[kProcesses]{};
};

#pragma pack(pop)
