// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/app/runtime_notice.h"

#include "frontend/app/auto_record.h"

#include <filesystem>
#include <utility>

namespace ce::frontend {
namespace {

// The file's leaf name: the folder is the user's own business and makes the line too long for a balloon.
std::string LeafName(const char* path) {
    if (!path || path[0] == '\0')
        return {};
    const std::u8string leaf =
        std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(path))).filename().u8string();
    return std::string(reinterpret_cast<const char*>(leaf.data()), leaf.size());
}

}  // namespace

std::optional<RuntimeNotice> DescribeRuntimeNotice(const ce_event_t& event) {
    switch (event.type) {
        case CE_EVENT_REPLAY_SAVED: {
            // A saved clip (include/cengine 03 "Replay Buffer"): say which file.
            if (event.status != CE_OK) {
                const std::string reason = event.message ? event.message : "the clip was not saved";
                return RuntimeNotice{"Replay save failed: " + reason, true};
            }
            // A saved clip may still carry a hint (a degraded save says what was lost): keep it visible.
            std::string text = "Replay saved: " + LeafName(event.data.finalized.output_path);
            if (event.message && event.message[0] != '\0')
                text += " - " + std::string(event.message);
            return RuntimeNotice{std::move(text), false};
        }
        case CE_EVENT_RECORDING_RECOVERED:
            // A recording a crash interrupted was repaired (libcengine 11, part 3): say where it is.
            return RuntimeNotice{"Recovered an interrupted recording: " + LeafName(event.data.finalized.output_path),
                                 false};
        case CE_EVENT_RECORDING_STATE:
            // Otherwise a second file, or a gap in the replay buffer, would appear without a reason.
            if (event.data.recording.failure != kRecordingFailureRestarting)
                return std::nullopt;
            return RuntimeNotice{event.data.recording.mode == CE_MODE_REPLAY_BUFFER
                                     ? "The recording process crashed. The replay buffer is starting again."
                                     : "The recording process crashed. A new recording is starting.",
                                 true};
        default:
            return std::nullopt;
    }
}

}  // namespace ce::frontend
