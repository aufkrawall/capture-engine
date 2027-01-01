#pragma once

#include <cstdint>
#include "common/ipc/command_outcome.h"

enum class RecordingStartIntent : uint8_t;

namespace ce::controller {

using CommandOutcome = ce::ipc::CommandOutcome;
enum class RecordingNotice { Clear, Requested, Finalizing, Failed, Live, StopResult, EndedByMedia };

struct RecordingSnapshot {
    bool requested = false;
    bool streaming = false;
    bool observedLive = false;
    RecordingStartIntent pendingIntent{};
    uint64_t request = 0;
    uint64_t pendingSince = 0;
    uint64_t requestedSince = 0;  // the accepted start of the current request; kept until it ends
    uint32_t lastFailure = 0;
    CommandOutcome lastStop = CommandOutcome::Accepted;
};

// Local request identity scopes delayed observations; it is not a new shared-memory epoch.
// Live/failure fields are independently published observations, not an atomic snapshot.
struct RecordingObservation {
    uint64_t request = 0;
    uint64_t now = 0;
    bool live = false;
    int64_t liveSince = 0;
    uint32_t failure = 0;
    uint64_t mediaEnded = 0;  // ce::media_end notice, raw: the media ended a live recording on its own
    bool mediaAvailable = true;
    bool injectAvailable = true;
};

// Why a session ended on a failure.
enum class RecordingFailure : uint8_t {
    Generic,    // it may be started again by anyone
    Integrity,  // automation must not start it again
    MediaLost,  // the media process was gone while the recording was live: a crash, nothing it reported itself
};

// Implementation/test transport and presentation seam. No renderer/config/codec dependencies.
class RecordingEffects {
public:
    virtual ~RecordingEffects() = default;
    virtual void PrepareIdentity() = 0;
    virtual bool PublishIntent(RecordingStartIntent intent, const char* reason) = 0;
    virtual bool EnsureMedia() = 0;
    virtual void EnsureSensor() = 0;
    virtual bool InjectConnected() const = 0;
    virtual CommandOutcome StartInject() = 0;
    virtual CommandOutcome StartAudioMedia() = 0;
    virtual CommandOutcome StopMedia(const char* reason, uint32_t timeoutMs) = 0;
    virtual CommandOutcome StopInject(const char* reason, uint32_t timeoutMs) = 0;
    virtual void ReleaseMedia() = 0;
    virtual void Notice(RecordingNotice notice, const RecordingSnapshot& snapshot, const char* reason,
                        uint64_t elapsedMs = 0, bool exact = false) = 0;
    virtual void ClearMediaFailure(uint32_t failure, bool mediaGone) = 0;
    // The last step of a failed session: ownership is already released.
    virtual void Failed(RecordingFailure failure) = 0;
};

// All operations run on the controller thread. Media phase/finalization stay media-owned.
class RecordingSession {
public:
    explicit RecordingSession(RecordingEffects& effects) : effects_(effects) {}
    RecordingSession(const RecordingSession&) = delete;
    RecordingSession& operator=(const RecordingSession&) = delete;

    RecordingSnapshot Snapshot() const { return state_; }
    uint32_t NextDiagnosticSerial() { return ++diagnosticSerial_; }
    CommandOutcome Start(RecordingStartIntent intent, uint64_t now, const char* reason);
    CommandOutcome Stop(const char* reason, uint64_t now);
    CommandOutcome Toggle(RecordingStartIntent intent, uint64_t now, const char* reason);
    void Observe(const RecordingObservation& observation);
    void Shutdown(const char* reason);

private:
    void ClearIntent(const char* reason);
    CommandOutcome StopChildEndpoints(const char* reason, uint32_t timeoutMs);
    void Fail(const char* reason, uint32_t failure, bool stopChild, RecordingFailure kind);
    void EndByMedia(const char* reason);
    RecordingEffects& effects_;
    RecordingSnapshot state_;
    uint32_t diagnosticSerial_ = 0;
    bool commandInFlight_ = false;
};

}  // namespace ce::controller
