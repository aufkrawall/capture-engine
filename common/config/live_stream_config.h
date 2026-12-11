#pragma once

#include "config.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace ce::live_stream {

inline constexpr std::string_view kInvalidTarget = "captureengine-live-invalid:";

Service ParseService(std::string_view value);
const char* ServiceName(Service service);

bool IsLiveStreamTarget(std::string_view value);
bool IsValidLiveStreamTarget(std::string_view value);
bool BuildLiveStreamTarget(std::string_view server, std::string_view streamKey, std::string* target);

bool ApplyProfile(const ProfileSettings& settings, VideoConfig* video, std::vector<AudioConfig>* audioSources,
                  std::string* error);

// Turns a session's copy of the settings into the stream it starts. False when no stream can start from them; the
// output is then kInvalidTarget, so the start fails instead of writing a local file. `error` never names the endpoint.
bool SelectStreamOutput(AppConfig& config, std::string* error = nullptr);

// Whether these settings can start a stream, and why not. `error` never names the endpoint.
bool CanStream(const AppConfig& config, std::string* error = nullptr);

// CanStream, or an application profile that turns streaming on by itself. Only a resolved profile knows its own
// destination, so the media helper has the last word there (SelectStreamOutput).
bool StreamingOffered(const AppConfig& config, std::string* error = nullptr);

// The degraded completions name the affected track(s): video and audio loss are reported apart.
OverlayNotificationType SelectOutputCompletionNotification(bool liveStream, bool canceled, bool outputPublished,
                                                            bool videoDegraded, bool audioDegraded);

bool IsSuccessfulSession(bool discardRequested, bool terminalFailure, int trailerResult, int closeResult,
                         int64_t finalDurationUs, uint64_t writtenVideoPackets);

size_t ComputeQueueBudgetBytes(int64_t totalBitsPerSecond);
bool ExceedsQueueBudget(size_t queuedBytes, size_t packetBytes, size_t limitBytes);

}  // namespace ce::live_stream
