// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// Internal to runtime/core and its tests: how a Runtime is assembled and the state its client-facing
// facade shares with the engine thread. Production code outside core never includes this header.

#include "common/platform/present_progress.h"
#include "runtime/children/host_children.h"
#include "runtime/children/process_residue.h"
#include "runtime/core/clock.h"
#include "runtime/core/core.h"
#include "runtime/core/event_queue.h"
#include "runtime/core/runtime_telemetry.h"
#include "runtime/core/settings_source.h"
#include "runtime/inject/target_launcher.h"
#include "runtime/platform/diagnostics_session.h"
#include "runtime/platform/session_claim.h"
#include "runtime/platform/setup_actions.h"
#include "runtime/screenshot/screenshotter.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

enum class RecordingStartIntent : uint8_t;
class HotkeySystem;

namespace ce::engine {

// The desktop status overlay as the engine drives it (runtime/desktop DesktopOverlay in production).
class DesktopPresence {
public:
    virtual ~DesktopPresence() = default;
    // Creates the overlay on first need, otherwise updates it. False only when creation failed.
    virtual bool Apply(const AppConfig& config, const char* reason) = 0;
    virtual void OnStartIntent(RecordingStartIntent intent) = 0;
    virtual void OnFinalizing() = 0;
    virtual void BeginCapture() = 0;
    virtual void EndCapture(bool saved) = 0;
    virtual void Stop() = 0;
};

// Everything the engine is built from. Runtime::Create fills it with the production parts; the core tests
// assemble the same engine from fakes. Factories run on the engine thread, so thread-affine components
// (hotkey registrations, COM users) belong to it.
// What a production runtime holds for the whole process session: the one-runtime-per-session claim and the
// diagnostics session (session directory, runtime log, crash dumps). Both outlive every line the engine thread logs.
struct ProcessSession {
    std::optional<ce::runtime::SessionClaim> claim;
    std::unique_ptr<ce::runtime::DiagnosticsSession> diagnostics;
    // This process's counters once the runtime's diagnostics exist; the facade reports what the runtime left behind
    // when it is destroyed ([RuntimeTeardown]), so create/destroy cycles in one client process show leaks (11, part 2).
    std::optional<ce::runtime::ProcessResidueSample> residueBaseline;
};

// A recording the recovery repaired (11, part 3), as the engine publishes it.
struct RecoveredRecordingInfo {
    std::string outputUtf8;
    int64_t endUs = 0;
};

struct RuntimeParts {
    RuntimeOptions options;
    std::function<std::unique_ptr<ce::runtime::HostChildren>(void (*pump)(), bool (*accepting)())> makeChildren;
    // The store behind `settings` (the same object) and behind the client-thread reader. Null when the source is a fake
    // without one: the reader then reads empty and refuses commits.
    std::shared_ptr<ce::runtime::SettingsStore> store;
    std::unique_ptr<SettingsSource> settings;
    std::function<std::unique_ptr<DesktopPresence>()> makeDesktop;  // used with CE_FEATURE_DESKTOP_OVERLAY
    HotkeySystem* hotkeys = nullptr;                                 // used with CE_FEATURE_GLOBAL_HOTKEYS
    // Whether this runtime can observe a key at all: its low-level keyboard hook is installed. Production leaves it
    // empty and the hook module is asked; a test states it, because no unit test installs a desktop-wide hook.
    std::function<bool()> hotkeyHookActive;
    // Platform setup (driver, elevation service, client autostart). Not owned; production passes SystemSetupBackend().
    // Null: setup requests are admitted and complete with CE_E_UNSUPPORTED.
    ce::runtime::SetupBackend* setup = nullptr;
    std::function<ce::runtime::ScreenshotCapture(const std::string&, const std::string&, const std::string&)> capture;
    std::function<ce::runtime::ScreenshotTargetIdentities()> screenshotIdentities;
    std::function<std::unique_ptr<ce::runtime::TargetLauncher>(const AppConfig&)> makeLauncher;
    Clock clock;
    bool vulkanResidency = false;  // registers the implicit Vulkan layer (resident; tests leave it off)
    bool heartbeat = false;        // window heartbeat service (tests leave it off)
    // The heartbeat's Present trace (production: elevation service display trace or own session). Null: no stall detection.
    std::function<std::unique_ptr<ce::present_progress::Feed>()> makePresentFeed;
    // Repairs interrupted recordings (11, part 3) on a worker thread the engine owns; `cancel` nonzero stops it.
    // `repairing` is called on that thread when a file is there to be repaired. Null: no recovery (tests that do not
    // exercise it).
    std::function<std::vector<RecoveredRecordingInfo>(const volatile long* cancel, const std::function<void()>& repairing)>
        recoverRecordings;
    // Where the API 2.3 telemetry and the hooked target are sampled (runtime_telemetry.h). Production passes
    // MakeInjectTelemetrySource; a test injects a scripted source, and an empty function reports no readings.
    std::function<std::unique_ptr<TelemetrySource>()> makeTelemetry;
    std::unique_ptr<ProcessSession> session;  // production only; the facade keeps it past the engine thread
};

// A command admitted by Submit, waiting for the engine thread.
struct PendingCommand {
    uint64_t request = 0;
    Command command;
    EventQueue::Reservation completion;
    EventQueue::Reservation screenshot;  // TakeScreenshot only: the SCREENSHOT event with its paths
    EventQueue::Reservation chord;       // HotkeyCaptureBegin only: the HOTKEY_CAPTURED event with its combo text
};

// The recently hooked processes, newest first. Bounded by kRecentTargetCapacity and never holding one PID twice: a
// process that is hooked again moves to the front instead of appearing a second time. Held inline in the shared state,
// so a client reads it without an allocation.
class RecentTargetRing {
public:
    // Records a sample of the hooked target. `target.pid` must be non-zero.
    void Touch(const TargetSnapshot& target) {
        // A re-hooked process moves to the front instead of appearing twice.
        for (uint32_t i = 0; i < count_; ++i) {
            if (entries_[i].pid != target.pid)
                continue;
            for (uint32_t j = i; j + 1 < count_; ++j)
                entries_[j] = entries_[j + 1];
            --count_;
            break;
        }
        // At the capacity the oldest entry is the one the shift overwrites.
        const uint32_t shifted = (std::min)(count_, kRecentTargetCapacity - 1);
        for (uint32_t i = shifted; i > 0; --i)
            entries_[i] = entries_[i - 1];
        entries_[0] = target;
        count_ = shifted + 1;
    }

    // Hands at most `capacity` entries to `visit`, newest first; `total` receives the ring's size. The entries stay
    // where they are: a reader writes or converts them into the client's own memory instead of copying the ring.
    void Visit(RecentTargetVisitor visit, void* context, uint32_t capacity, uint32_t* total) const {
        const uint32_t visited = visit ? (std::min)(capacity, count_) : 0;
        for (uint32_t i = 0; i < visited; ++i)
            visit(i, entries_[i], context);
        if (total)
            *total = count_;
    }

private:
    std::array<TargetSnapshot, kRecentTargetCapacity> entries_{};  // [0] is the newest
    uint32_t count_ = 0;
};

// State shared by the facade (any client thread) and the engine thread.
struct EngineShared {
    std::unique_ptr<EventQueue> events;
    mutable std::mutex mutex;
    std::deque<PendingCommand> commands;  // guarded by mutex
    StatusSnapshot status;                // guarded by mutex
    TargetSnapshot target;                // guarded by mutex; pid 0 = nothing hooked
    RecentTargetRing recentTargets;       // guarded by mutex
    uint64_t nextRequest = 0;             // guarded by mutex
    bool shutdownRequested = false;       // guarded by mutex
    HardwareSensorsConfig hardwareSensors;  // guarded by mutex; the applied sensor settings, read by SetupState
    HANDLE wake = nullptr;                // auto-reset: commands queued or shutdown requested
    HANDLE stopped = nullptr;             // manual-reset: the engine thread finished
};

class Runtime::Impl {
public:
    Impl(RuntimeParts parts, std::unique_ptr<EventQueue> events, ce_status_t* status);
    ~Impl();
    Admission Submit(Command command);
    StatusSnapshot Status() const;
    bool Target(TargetSnapshot& out) const;
    void VisitRecentTargets(RecentTargetVisitor visit, void* context, uint32_t capacity, uint32_t* total) const;
    void RequestShutdown();
    bool WaitStopped(uint32_t timeoutMs);
    bool Started() const { return thread_ != nullptr; }

    EngineShared shared;
    SettingsReader settings;  // client-thread view of the store; outlives the engine thread with this object
    ce::runtime::SetupBackend* setup = nullptr;  // the engine's backend, read for status on client threads

private:
    std::unique_ptr<ProcessSession> session_;  // released after the engine thread joined
    HANDLE thread_ = nullptr;                  // the engine thread (EngineThreadMain)
    // Asked at every capture begin, on the client's thread: a runtime whose keyboard hook never installed cannot
    // observe a chord, so it refuses the capture instead of arming one that could only time out.
    std::function<bool()> hotkeyHookActive;
};

class RuntimeFactory {
public:
    // Starts an engine from `parts`. Null when the event queue or the engine thread cannot be created.
    static std::unique_ptr<Runtime> Assemble(RuntimeParts parts, ce_status_t* status = nullptr);
};

// The engine thread's body (engine.cpp). Returns after the shutdown sequence; signals `shared.stopped`.
void RunEngine(RuntimeParts parts, EngineShared& shared);

}  // namespace ce::engine
