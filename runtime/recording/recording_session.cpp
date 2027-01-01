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

bool CapturesVideo(RecordingStartIntent intent) {
    return intent == RecordingStartIntent::Video || intent == RecordingStartIntent::ReplayBuffer ||
           intent == RecordingStartIntent::Streaming;
}
}  // namespace

void RecordingSession::ClearIntent(const char* reason) {
    state_.requested = false;
    state_.pendingIntent = RecordingStartIntent::Idle;
    state_.pendingSince = 0;
    state_.requestedSince = 0;
    effects_.PublishIntent(RecordingStartIntent::Idle, reason);
    effects_.Notice(RecordingNotice::Requested, state_, reason);
}

void RecordingSession::Fail(const char* reason, uint32_t failure, bool stopChild, RecordingFailure kind) {
    CommandGuard command(commandInFlight_);
    state_.lastFailure = failure;
    ClearIntent(reason);
    if (stopChild)
        StopChildEndpoints(reason, 1000);
    effects_.Notice(RecordingNotice::Failed, state_, reason);
    effects_.ClearMediaFailure(failure, kind == RecordingFailure::MediaLost);
    effects_.Failed(kind);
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

CommandOutcome RecordingSession::Start(RecordingStartIntent intent, uint64_t now, const char* reason) {
    if (commandInFlight_ || state_.requested || intent == RecordingStartIntent::Idle)
        return CommandOutcome::Rejected;
    CommandGuard command(commandInFlight_);
    state_.requested = true;
    state_.observedLive = false;
    state_.lastFailure = 0;
    state_.streaming = intent == RecordingStartIntent::Streaming;
    state_.pendingIntent = intent;
    state_.pendingSince = now;
    state_.requestedSince = now;
    ++state_.request;
    const uint64_t request = state_.request;
    effects_.PrepareIdentity();
    effects_.Notice(RecordingNotice::Clear, state_, reason);
    const bool published = effects_.PublishIntent(intent, reason);
    effects_.Notice(RecordingNotice::Requested, state_, reason);
    // The Replay Buffer and a stream share the video capture path: the media needs the display-timing sensor exactly
    // as a regular video recording does.
    if (CapturesVideo(intent))
        effects_.EnsureSensor();
    if (!state_.requested || state_.request != request)
        return CommandOutcome::Rejected;
    const bool ready = effects_.EnsureMedia();
    if (!state_.requested || state_.request != request)
        return CommandOutcome::Rejected;
    if (!ready) {
        if (intent == RecordingStartIntent::AudioOnly)
            Fail("audio-only media readiness failure", 0, false, RecordingFailure::Generic);
        else
            Fail("media readiness failure", 0, false, RecordingFailure::Generic);
        return CommandOutcome::Rejected;
    }
    // Only the published intent tells the media that this start is a stream. Without it the helpers would take the
    // start for a recording and write a file nobody asked for.
    if (intent == RecordingStartIntent::Streaming && !published &&
        !effects_.PublishIntent(intent, "stream shared-state retry")) {
        Fail("stream intent not published", 0, false, RecordingFailure::Generic);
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
             0, false, RecordingFailure::Generic);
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

CommandOutcome RecordingSession::Toggle(RecordingStartIntent intent, uint64_t now, const char* reason) {
    return state_.requested ? Stop(reason, now) : Start(intent, now, reason);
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
    // The Replay Buffer and a stream capture video exactly as a regular recording does, so all need the inject
    // endpoint.
    const bool needsInject = CapturesVideo(state_.pendingIntent);
    if (observation.failure != 0) {
        Fail("recording failure", observation.failure, true, RecordingFailure::Integrity);
    } else if (ce::media_end::EndsRequest(ended, state_.requestedSince)) {
        EndByMedia(ce::media_end::ReasonName(ended.reason));
    } else if (state_.pendingIntent != RecordingStartIntent::Idle &&
               (!observation.mediaAvailable || (needsInject && !observation.injectAvailable))) {
        Fail("required child exited before recording live", 0, true, RecordingFailure::Generic);
    } else if (state_.observedLive && !observation.mediaAvailable) {
        Fail("media process exited while recording live", 0, false, RecordingFailure::MediaLost);
    }
}

void RecordingSession::Shutdown(const char* reason) {
    ClearIntent(reason);
}

}  // namespace ce::controller
