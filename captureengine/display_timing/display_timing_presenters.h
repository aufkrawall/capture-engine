#pragma once

#include <dxgi.h>

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "common/logging/log_meter.h"
#include "display_timing_service.h"

// Whose pictures the screen shows when the hooked game itself presents none.
//
// Some games hand their pictures to a second process: a bridge that lets a 32-bit game use a 64-bit renderer starts
// that renderer as a child, and only the child ever presents. The hook sits in the game and counts its frames there,
// while every display event carries the child's process ID, so a service that follows the game alone never publishes
// anything. The hook announces such a child only for Vulkan and only when it runs in it too.
//
// The census counts who presents, for every process: the events arrive system-wide anyway. A child is followed only
// while the game stays silent, so a launcher or a crash handler with a window of its own never replaces a game that
// presents.

namespace display_timing_presenters {

constexpr uint64_t kWindowMs = 2000;
// Presents in one window that make a process one that presents: 5 a second, which a very slow game still reaches and
// the odd present of a tool window does not.
constexpr uint32_t kSustainedPresents = 10;
constexpr std::size_t kMaxProcesses = 64;

struct Presenter {
    uint32_t processId = 0;
    uint32_t presents = 0;
};

struct Window {
    std::vector<Presenter> presenters;
    uint64_t durationMs = kWindowMs;

    uint32_t PresentsOf(uint32_t processId) const;
};

// Fed by the trace callback, under the service's lock.
class Census {
public:
    // One frame passes both: the runtime's Present and the packet it becomes. Either can be missing - DirectDraw has no
    // runtime event - so a process has presented as often as the more frequent of the two says.
    // `flags` are the Present's: one with DXGI_PRESENT_TEST only asks whether the window is visible and shows nothing.
    void ObserveRuntimePresent(uint32_t processId, uint32_t flags) {
        if ((flags & DXGI_PRESENT_TEST) == 0)
            ++CountOf(processId).runtime;
    }
    void ObservePresentPacket(uint32_t processId) { ++CountOf(processId).packets; }

    // The counts of a window that is over, or nothing while it lasts.
    std::optional<Window> TakeWindow(uint64_t nowMs);

private:
    struct Count {
        uint32_t processId = 0;
        uint32_t runtime = 0;
        uint32_t packets = 0;
    };
    Count& CountOf(uint32_t processId);

    std::vector<Count> counts_;
    Count overflow_;  // processes beyond the bound, never reported
    uint64_t windowStartMs_ = 0;
};

// The processes of one moment.
class ProcessTree {
public:
    struct Entry {
        uint32_t processId = 0;
        uint32_t parentId = 0;
        std::string name;  // the program's file name, for the log
    };
    // When a process was started (FILETIME ticks), or 0 when that cannot be read.
    using StartTime = std::function<uint64_t(uint32_t)>;

    ProcessTree(std::vector<Entry> entries, StartTime startTime);
    static ProcessTree Capture();

    // Whether `ancestor` started `processId`, itself or through others. Windows reuses process IDs and keeps the ID of
    // a parent that is gone, so a parent younger than its child is somebody else, and one whose age cannot be read is
    // not believed.
    bool StartedBy(uint32_t processId, uint32_t ancestor) const;
    bool Running(uint32_t processId) const { return Find(processId) != nullptr; }
    std::string NameOf(uint32_t processId) const;

private:
    const Entry* Find(uint32_t processId) const;

    std::vector<Entry> entries_;
    StartTime startTime_;
};

// The renderer to follow per target; owned by the one thread that updates the targets.
class RendererSearch {
public:
    using CaptureTree = std::function<ProcessTree()>;
    explicit RendererSearch(CaptureTree capture = &ProcessTree::Capture) : capture_(std::move(capture)) {}

    // Fills in the renderer of every target whose hook announced none. `window` is a finished census window, if one is
    // due; between two windows the previous answer stands.
    void Resolve(std::vector<DisplayTimingTarget>& targets, const std::optional<Window>& window, uint64_t nowMs);
    // The renderer found for a target, or 0: also for one the hook announced, which it runs in itself.
    uint32_t FoundFor(uint32_t sourcePid) const;

private:
    struct State {
        uint32_t renderer = 0;
        ce::log_meter::ChangeGate silentGate{60'000};
    };
    void Judge(uint32_t source, State& state, const Window& window, uint64_t nowMs);

    CaptureTree capture_;
    std::map<uint32_t, State> states_;  // by source process ID
};

}  // namespace display_timing_presenters
