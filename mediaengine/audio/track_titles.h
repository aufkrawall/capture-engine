#pragma once

#include <algorithm>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "audio_route_plan.h"
#include "common/config/audio_device_selector.h"

// What a recording calls its audio tracks, so a player or an editor shows "Microphone" instead of "Track 2".
//
// A title says what kind of sound is on a track, not whose: Windows names a device "Headphones (Anna's AirPods)", and a
// recording is made to be passed on, so only the part before the brackets is written.

namespace ce::audio {

// What Windows calls an endpoint without the device behind it: "Speakers (Realtek Audio)" -> "Speakers".
inline std::string EndpointDescription(std::string_view name) {
    const size_t bracket = name.find(" (");
    return std::string(bracket == 0 || bracket == std::string_view::npos ? name : name.substr(0, bracket));
}

namespace detail {

inline std::string ProgramTitle(std::string_view process) {
    const size_t separator = process.find_last_of("\\/");
    if (separator != std::string_view::npos)
        process.remove_prefix(separator + 1);
    constexpr std::string_view kExtension = ".exe";
    if (process.size() > kExtension.size() &&
        audio_device::EqualsIgnoringCase(process.substr(process.size() - kExtension.size()), kExtension))
        process.remove_suffix(kExtension.size());
    return process.empty() ? "Application audio" : std::string(process);
}

}  // namespace detail

// One title per track of the plan. `endpointName` answers the name Windows shows for the device a source names, empty
// when it is not connected.
inline std::map<int, std::string> TrackTitles(const AudioRoutePlan& plan, const std::vector<AudioConfig>& sources,
                                              const std::function<std::string(const AudioConfig&)>& endpointName) {
    std::map<int, std::vector<std::string>> parts;
    std::map<int, std::vector<std::string>> programs;
    for (const AudioRoutePlan::Route& route : plan.routes) {
        const AudioConfig& source = sources[route.source];
        const bool microphone = source.sourceType == AudioConfig::Microphone;
        std::string title;
        if (source.sourceType == AudioConfig::AppAudio) {
            programs[route.track].push_back(detail::ProgramTitle(source.processName));
            continue;
        }
        switch (audio_device::ClassifySelector(source.device)) {
            case audio_device::Selector::Default:
                title = microphone ? "Microphone" : "System audio";
                break;
            case audio_device::Selector::Communications:
                title = microphone ? "Microphone" : "Communications audio";
                break;
            case audio_device::Selector::Device: {
                const std::string name = endpointName(source);
                // An id says nothing to a person; a name that is not connected still does.
                title = !name.empty()               ? EndpointDescription(name)
                        : source.device[0] != '{' ? EndpointDescription(source.device)
                        : microphone                ? "Microphone"
                                                    : "Output device";
                break;
            }
        }
        std::vector<std::string>& titles = parts[route.track];
        if (std::find(titles.begin(), titles.end(), title) == titles.end())
            titles.push_back(title);
    }
    // The games of a shared track are recorded whenever one of them runs: a list of all of them would name the wrong ones.
    for (auto& [track, names] : programs) {
        if (names.size() > 2)
            names = {"Application audio"};
        parts[track].insert(parts[track].end(), names.begin(), names.end());
    }

    std::map<int, std::string> titles;
    std::map<std::string, int> used;
    for (const auto& [track, names] : parts) {
        std::string title;
        for (const std::string& name : names)
            title += (title.empty() ? "" : " + ") + name;
        const int count = ++used[title];
        titles[track] = count == 1 ? title : title + " " + std::to_string(count);
    }
    return titles;
}

}  // namespace ce::audio
