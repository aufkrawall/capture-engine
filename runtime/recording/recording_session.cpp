#include "recording_session.h"

#include "common/capture/media_ended_recording.h"
#include "common/capture/recording_lifecycle.h"

namespace ce::controller {
namespace {
struct CommandGuard {
    bool& flag;
    bool previous;
    explicit CommandGuard(bool& value) : flag(value), previous(value) { flag = true; }
    ~CommandGuard() { flag = previous; }
};
}  // namespace

void RecordingSession::ClearIntent(const char* reason) {
    state_.requested = false;
    state_.pendingIntent = RecordingStartIntent::Idle;
    state_.pendingSince = 0;
    state_.requestedSince = 0;
    effects_.PublishIntent(RecordingStartIntent::Idle, reason);
    effects_.Notice(RecordingNotice::Requested, state_, reason);
}

void RecordingSession::Fail(const char* reason, uint32_t failure, bool mediaGone, bool stopChild,
                            bool disableAutomatic) {
    CommandGuard command(commandInFlight_);
    ClearIntent(reason);
    if (stopChild)
        StopChildEndpoints(reason, 1000);
    effects_.Notice(RecordingNotice::Failed, state_, reason);
    effects_.ClearMediaFailure(failure, mediaGone);
    if (disableAutomatic)
        effects_.DisableAutomaticRecording();
}

// The media ended the live recording itself (ce::media_end) and finalizes it as after a requested stop. Its child is
// retired without a stop command - it is finalizing and would not answer - so its exit reports this recording's
// finalization instead of being taken for a crash. The hook-facing live state is released as for a gone child: the
// media releases the same state when it stops, and one that died after its notice cannot.
void RecordingSession::EndByMedia(const char* reason) {
    CommandGuard command(commandInFlight_);
    ClearIntent(reason);
    effects_.Notice(RecordingNotice::EndedByMedia, state_, reason);
    effects_.ClearMediaFailure(0, true);
    effects_.ReleaseMedia();
}

CommandOutcome RecordingSession::Start(RecordingStartIntent intent, bool streaming, uint64_t now,
                                       const char* reason) {
    if (commandInFlight_ || state_.requested || intent == RecordingStartIntent::Idle)
        return CommandOutcome::Rejected;
    CommandGuard command(commandInFlight_);
    state_.requested = true;
    state_.observedLive = false;
    state_.streaming = streaming && intent == RecordingStartIntent::Video;
    state_.pendingIntent = intent;
    state_.pendingSince = now;
    state_.requestedSince = now;
    ++state_.request;
    const uint64_t request = state_.request;
    effects_.PrepareIdentity();
    effects_.Notice(RecordingNotice::Clear, state_, reason);
    const bool published = effects_.PublishIntent(intent, reason);
    effects_.Notice(RecordingNotice::Requested, state_, reason);
    // The Replay Buffer shares the video capture path: the media needs the display-timing sensor exactly as a
    // regular video recording does.
    if (intent == RecordingStartIntent::Video || intent == RecordingStartIntent::ReplayBuffer)
        effects_.EnsureSensor();
    if (!state_.requested || state_.request != request)
        return CommandOutcome::Rejected;
    const bool ready = effects_.EnsureMedia();
    if (!state_.requested || state_.request != request)
        return CommandOutcome::Rejected;
    if (!ready) {
        if (intent == RecordingStartIntent::AudioOnly)
            Fail("audio-only media readiness failure", 0, false, false, false);
        else
            Fail("media readiness failure", 0, false, false, false);
        return CommandOutcome::Rejected;
    }
    CommandOutcome outcome = CommandOutcome::Rejected;
    if (intent == RecordingStartIntent::AudioOnly) {
        if (!published)
            effects_.PublishIntent(intent, "audio-only shared-state retry");
        if (effects_.InjectConnected())
            outcome = effects_.StartInject();
        if (!state_.requested || state_.request != request)
            return CommandOutcome::Rejected;
        const auto direct = effects_.StartAudioMedia();
        if (direct == CommandOutcome::Accepted || outcome != CommandOutcome::Accepted)
            outcome = direct;
    } else if (effects_.InjectConnected()) {
        outcome = effects_.StartInject();
        // Preserve the existing bounded retry; channel teardown may make it a no-op.
        if (state_.requested && state_.request == request && outcome != CommandOutcome::Accepted)
            outcome = effects_.StartInject();
    }
    if (!state_.requested || state_.request != request)
        return CommandOutcome::Rejected;
    if (outcome != CommandOutcome::Accepted) {
        Fail(intent == RecordingStartIntent::AudioOnly ? "audio-only start command failure"
             : effects_.InjectConnected() ? "inject start command failure" : "inject unavailable",
             0, false, false, false);
    }
    return outcome;
}

CommandOutcome RecordingSession::Stop(const char* reason, uint64_t now) {
    CommandGuard command(commandInFlight_);
    const bool active = state_.requested || state_.pendingIntent != RecordingStartIntent::Idle;
    const uint64_t pendingMs = state_.pendingSince && now >= state_.pendingSince ? now - state_.pendingSince : 0;
    ClearIntent(reason);
    if (!active)
        return CommandOutcome::Accepted;
    effects_.Notice(RecordingNotice::Finalizing, state_, reason, pendingMs);
    state_.lastStop = StopChildEndpoints(reason, 5000);
    return state_.lastStop;
}

CommandOutcome RecordingSession::StopChildEndpoints(const char* reason, uint32_t timeoutMs) {
    // Media acknowledges before finalization. Only a missing acceptance uses
    // inject fallback; neither an unknown acknowledgement nor a rejection proves
    // that no output exists. Release the endpoint before permitting a new start.
    const auto media = effects_.StopMedia(reason, timeoutMs);
    auto outcome = media;
    if (media != CommandOutcome::Accepted) {
        const auto inject = effects_.StopInject(reason, timeoutMs);
        if (inject == CommandOutcome::Accepted)
            outcome = CommandOutcome::Accepted;
        else if (media == CommandOutcome::AcknowledgementUnknown ||
                 inject == CommandOutcome::AcknowledgementUnknown)
            outcome = CommandOutcome::AcknowledgementUnknown;
        else
            outcome = CommandOutcome::Rejected;
    }
    effects_.ReleaseMedia();
    state_.lastStop = outcome;
    effects_.Notice(RecordingNotice::StopResult, state_, reason);
    return outcome;
}

CommandOutcome RecordingSession::Toggle(RecordingStartIntent intent, bool streaming, uint64_t now,
                                        const char* reason) {
    return state_.requested ? Stop(reason, now) : Start(intent, streaming, now, reason);
}

void RecordingSession::Observe(const RecordingObservation& observation) {
    if (!state_.requested || observation.request != state_.request)
        return;
    // A preceding session's live bit/stamp can outlive the endpoint; it cannot confirm this start.
    const bool staleLiveStamp = observation.liveSince > 0 && state_.pendingSince != 0 &&
                               static_cast<uint64_t>(observation.liveSince) < state_.pendingSince;
    if (observation.live && !staleLiveStamp && state_.pendingIntent != RecordingStartIntent::Idle) {
        const auto timing = ce::recording_lifecycle::ResolveRecordingStartupTiming(
            state_.pendingSince, observation.liveSince, observation.now);
        state_.observedLive = true;
        effects_.Notice(RecordingNotice::Live, state_, "media live", timing.startupMs, timing.exact);
        state_.pendingSince = 0;
        state_.pendingIntent = RecordingStartIntent::Idle;
    }
    const ce::media_end::Notice ended = ce::media_end::Decode(observation.mediaEnded);
    // The Replay Buffer captures video exactly as a regular recording does, so both need the inject endpoint.
    const bool needsInject = state_.pendingIntent == RecordingStartIntent::Video ||
                             state_.pendingIntent == RecordingStartIntent::ReplayBuffer;
    if (observation.failure != 0) {
        Fail("recording failure", observation.failure, false, true, true);
    } else if (ce::media_end::EndsRequest(ended, state_.requestedSince)) {
        EndByMedia(ce::media_end::ReasonName(ended.reason));
    } else if (state_.pendingIntent != RecordingStartIntent::Idle &&
               (!observation.mediaAvailable || (needsInject && !observation.injectAvailable))) {
        Fail("required child exited before recording live", 0, false, true, false);
    } else if (state_.observedLive && !observation.mediaAvailable) {
        Fail("media process exited while recording live", 0, true, false, true);
    }
}

void RecordingSession::Shutdown(const char* reason) {
    ClearIntent(reason);
}

}  // namespace ce::controller
