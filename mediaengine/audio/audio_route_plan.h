#pragma once

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "common/config/config.h"
#include "mediaengine/audio/audio_sync_utils.h"

// Which configured audio source is recorded on which track. A source may feed several tracks and a track may mix several
// sources, but one physical capture never feeds the same track twice: the sum of two copies of one signal is 6 dB louder,
// and combs when the two captures are not sample-aligned.

namespace ce::audio {

// The physical capture a source needs. Sources with the same identity share one capture.
inline std::string CaptureIdentity(const AudioConfig& source) {
    if (source.sourceType == AudioConfig::AppAudio) {
        std::string identity =
            "app:" + AppAudioTrackIdentity(source.processName, static_cast<unsigned long>(source.processId), 0);
        for (const WhitelistEntry& exclusion : source.processExclusions) {
            identity += ":" + std::to_string(static_cast<unsigned>(exclusion.mode)) + ":" +
                        std::to_string(exclusion.pattern.size()) + ":" + exclusion.pattern;
        }
        return identity;
    }
    std::string device = source.device.empty() ? "<default>" : source.device;
    std::transform(device.begin(), device.end(), device.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return (source.sourceType == AudioConfig::Microphone ? "input:" : "output:") + device;
}

struct AudioRoutePlan {
    struct Route {
        size_t source = 0;  // index into the configured sources
        int track = 0;
    };
    std::vector<Route> routes;
    std::vector<Route> duplicates;  // dropped: the same capture already feeds that track
};

inline AudioRoutePlan PlanAudioRoutes(const std::vector<AudioConfig>& sources) {
    AudioRoutePlan plan;
    std::set<std::pair<int, std::string>> fed;
    for (size_t index = 0; index < sources.size(); ++index) {
        const AudioConfig& source = sources[index];
        if (!source.enabled)
            continue;
        std::vector<int> tracks = source.tracks;
        if (tracks.empty())
            tracks.push_back(static_cast<int>(index) + 1);
        const std::string identity = CaptureIdentity(source);
        for (const int track : tracks) {
            const bool first = fed.emplace(track, identity).second;
            (first ? plan.routes : plan.duplicates).push_back({index, track});
        }
    }
    return plan;
}

}  // namespace ce::audio
