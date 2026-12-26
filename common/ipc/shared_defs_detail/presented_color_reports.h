#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

// What the hooked games present, in which window and how large, one entry per process: this layout outlives games, and two of them
// can run at once. A game reports for itself, so it neither inherits the answer of the one before nor loses its own to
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

// One 32-bit value per process, in as many places as processes can report at once.
class PerProcessValues {
public:
    // More than the games that run at once: the host withdraws those of ended processes (RetireEnded).
    static constexpr size_t kProcesses = 16;

    uint32_t Of(uint32_t pid) const {
        if (pid != 0) {
            for (const auto& entry : entries_) {
                const uint64_t value = entry.load(std::memory_order_acquire);
                if (PidOf(value) == pid)
                    return static_cast<uint32_t>(value);
            }
        }
        return 0;
    }

    // `change` makes the new value out of the present one (0 without any). An unchanged value writes nothing. False
    // when all places belong to others.
    template <typename Change>
    bool Update(uint32_t pid, Change&& change) {
        if (pid == 0)
            return false;
        for (auto& entry : entries_) {
            uint64_t value = entry.load(std::memory_order_acquire);
            while (PidOf(value) == pid) {
                const uint64_t next = Pack(pid, change(static_cast<uint32_t>(value)));
                if (value == next || entry.compare_exchange_weak(value, next, std::memory_order_acq_rel))
                    return true;
            }
        }
        const uint64_t first = Pack(pid, change(0u));
        for (auto& entry : entries_) {
            uint64_t vacant = 0;
            if (entry.compare_exchange_strong(vacant, first, std::memory_order_acq_rel) || PidOf(vacant) == pid)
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

    // Windows hands process ids out again, so the value of an ended process would become that of a later one. Only what
    // was there when the process was found to have ended goes.
    template <typename IsAlive>
    void RetireEnded(IsAlive&& isAlive) {
        for (auto& entry : entries_) {
            uint64_t value = entry.load(std::memory_order_acquire);
            const uint32_t pid = PidOf(value);
            if (pid != 0 && !isAlive(pid))
                entry.compare_exchange_strong(value, 0, std::memory_order_acq_rel);
        }
    }

    void CopyFrom(const PerProcessValues& other) {
        for (size_t i = 0; i < kProcesses; ++i)
            entries_[i].store(other.entries_[i].load(std::memory_order_acquire), std::memory_order_release);
    }

private:
    static uint64_t Pack(uint32_t pid, uint32_t value) {
        return (static_cast<uint64_t>(pid) << 32) | value;
    }
    static uint32_t PidOf(uint64_t entry) {
        return static_cast<uint32_t>(entry >> 32);
    }

    std::atomic<uint64_t> entries_[kProcesses]{};  // process id << 32 | value; 0: vacant
};

class PresentedColorReports {
public:
    static constexpr size_t kProcesses = PerProcessValues::kProcesses;

    struct Picture {
        PresentedColor color = PresentedColor::NotReported;
        uint32_t window = 0;
    };
    // The game's picture. Both observers see the same one where a game is translated to Vulkan or a driver presents
    // Vulkan through DXGI. In two windows they see two, and the larger one is the game's.
    Picture PictureOf(uint32_t pid) const {
        const uint32_t colors = colors_.Of(pid);
        const Picture dxgi{ColorOf(colors, PresentedColorObserver::kDxgi), WindowOf(pid, PresentedColorObserver::kDxgi)};
        const Picture vulkan{ColorOf(colors, PresentedColorObserver::kVulkan),
                             WindowOf(pid, PresentedColorObserver::kVulkan)};
        if (dxgi.color == PresentedColor::NotReported || vulkan.color == PresentedColor::NotReported)
            return dxgi.color != PresentedColor::NotReported ? dxgi : vulkan;
        if (CanBeSameWindow(dxgi.window, vulkan.window))
            return {SettlePresentedColor(dxgi.color, vulkan.color), vulkan.window != 0 ? vulkan.window : dxgi.window};
        return PixelsOf(pid, PresentedColorObserver::kDxgi) > PixelsOf(pid, PresentedColorObserver::kVulkan) ? dxgi
                                                                                                             : vulkan;
    }
    PresentedColor Of(uint32_t pid) const {
        return PictureOf(pid).color;
    }
    // What a frame shows whose own swapchain in `window` presents `color`, as `observer` sees it. The other observer adds
    // to that only what it saw of the same swapchain.
    PresentedColor FrameColor(uint32_t pid, PresentedColor color, PresentedColorObserver observer,
                              uint32_t window) const {
        const bool isVulkan = observer == PresentedColorObserver::kVulkan;
        const auto other = isVulkan ? PresentedColorObserver::kDxgi : PresentedColorObserver::kVulkan;
        if (!CanBeSameWindow(window, WindowOf(pid, other)))
            return color;
        if (isVulkan)
            return SettlePresentedColor(Of(pid, other), color);
        // DXGI knows what the game declared to it. Only what it left open is asked of the Vulkan swapchain behind it.
        return color == PresentedColor::Undeclared ? SettlePresentedColor(color, Of(pid, other)) : color;
    }
    // What one observer reported alone.
    PresentedColor Of(uint32_t pid, PresentedColorObserver observer) const {
        return ColorOf(colors_.Of(pid), observer);
    }

    // Called with every Present: an unchanged answer writes nothing. False when all entries belong to others.
    bool Report(uint32_t pid, PresentedColor color, PresentedColorObserver observer = PresentedColorObserver::kDxgi) {
        return colors_.Update(pid, [&](uint32_t colors) {
            return (colors & ~(kColorMask << ShiftOf(observer))) | (static_cast<uint32_t>(color) << ShiftOf(observer));
        });
    }

    // The window the swapchain is in and the size of its picture. Handles of windows have 32 significant bits, in 64-bit
    // processes as well.
    bool ReportWindow(uint32_t pid, uint32_t window, uint64_t pixels = 0,
                      PresentedColorObserver observer = PresentedColorObserver::kDxgi) {
        const uint32_t size = pixels < UINT32_MAX ? static_cast<uint32_t>(pixels) : UINT32_MAX;
        return pixels_[IndexOf(observer)].Update(pid, [size](uint32_t) { return size; }) &&
               windows_[IndexOf(observer)].Update(pid, [window](uint32_t) { return window; });
    }
    // The window the process presents in.
    uint32_t WindowOf(uint32_t pid) const {
        return PictureOf(pid).window;
    }
    uint32_t WindowOf(uint32_t pid, PresentedColorObserver observer) const {
        return windows_[IndexOf(observer)].Of(pid);
    }

    // The process ended or its hook stopped speaking for it.
    void Withdraw(uint32_t pid) {
        colors_.Withdraw(pid);
        ForWindows([pid](PerProcessValues& values) { values.Withdraw(pid); });
    }
    // One observer sees no swapchain of the process any more.
    void Withdraw(uint32_t pid, PresentedColorObserver observer) {
        if (Of(pid, observer) != PresentedColor::NotReported)
            Report(pid, PresentedColor::NotReported, observer);
    }

    template <typename IsAlive>
    void RetireEnded(IsAlive&& isAlive) {
        colors_.RetireEnded(isAlive);
        ForWindows([&isAlive](PerProcessValues& values) { values.RetireEnded(isAlive); });
    }

    void CopyFrom(const PresentedColorReports& other) {
        colors_.CopyFrom(other.colors_);
        for (size_t i = 0; i < kObservers; ++i) {
            windows_[i].CopyFrom(other.windows_[i]);
            pixels_[i].CopyFrom(other.pixels_[i]);
        }
    }

private:
    static constexpr uint32_t kColorMask = 0xFF;
    static constexpr size_t kObservers = 2;

    static size_t IndexOf(PresentedColorObserver observer) {
        return static_cast<size_t>(observer);
    }
    static uint32_t ShiftOf(PresentedColorObserver observer) {
        return static_cast<uint32_t>(observer) * 8;
    }
    // A swapchain for composition names no window.
    static bool CanBeSameWindow(uint32_t one, uint32_t other) {
        return one == 0 || other == 0 || one == other;
    }
    uint32_t PixelsOf(uint32_t pid, PresentedColorObserver observer) const {
        return pixels_[IndexOf(observer)].Of(pid);
    }
    template <typename Do>
    void ForWindows(Do&& act) {
        for (size_t i = 0; i < kObservers; ++i) {
            act(windows_[i]);
            act(pixels_[i]);
        }
    }
    static PresentedColor ColorOf(uint32_t colors, PresentedColorObserver observer) {
        return static_cast<PresentedColor>((colors >> ShiftOf(observer)) & kColorMask);
    }

    PerProcessValues colors_;  // one byte for each PresentedColorObserver
    PerProcessValues windows_[kObservers];
    PerProcessValues pixels_[kObservers];
};

#pragma pack(pop)
