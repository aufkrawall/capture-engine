// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The audio routing the loader resolved: one entry per audio source section the settings file names, recorded or not.
//
// AppConfig::audioSources holds only the sources a recording opens, because that is all the capture path needs. A
// person editing the routing needs more: which source exists but is switched off, which one the loader skipped and why,
// and the tracks each one lands on after the loader's own defaults - a numbered source's default track is N+10 (N+20 for
// a microphone), a profile's follows its position among the profiles - so a page never re-derives a loader rule. The
// loader (config_load_audio.cpp) fills this beside audioSources, from the same values, in the same order; the settings
// snapshot publishes it (runtime/core/settings_introspection.cpp, "audio").

#include <cstdint>
#include <string>
#include <vector>

struct AudioRoute {
    enum class Kind : uint8_t { System, Microphone, Application };
    enum class State : uint8_t {
        Recorded,    // a recording opens this source
        Disabled,    // the section's own switch is off
        Superseded,  // [SystemAudio] without an explicit `enabled` while a numbered output source exists: the loader
                     // records only the numbered sources then (config_load_audio.cpp, "An explicit main source stays
                     // active alongside numbered sources")
        NoTarget,    // an application source with no process to follow
    };

    Kind kind = Kind::System;
    State state = State::Recorded;
    // The section that holds the source, spelled the canonical way: "SystemAudio", "SystemAudio.2", "Microphone",
    // "Microphone.1", "AppAudio.3", or a profile's own section ("Profile.hots"), whose keys are `audio_enabled` and
    // `audio_track`. A legacy [Audio]/[Audio.N] spelling is reported as the SystemAudio section the loader reads it for.
    std::string section;
    // Application: the process the source follows, UTF-8. A device source's endpoint is not repeated here: the page
    // reads the section's own `device` text, which is the spelling a person typed.
    std::string process;
    std::vector<int> tracks;  // after the loader's defaults; never empty
};

// A stable name for each state, the one the snapshot writes.
inline const char* AudioRouteStateName(AudioRoute::State state) {
    switch (state) {
        case AudioRoute::State::Recorded:
            return "recorded";
        case AudioRoute::State::Disabled:
            return "disabled";
        case AudioRoute::State::Superseded:
            return "superseded";
        case AudioRoute::State::NoTarget:
            return "no_target";
    }
    return "recorded";
}

inline const char* AudioRouteKindName(AudioRoute::Kind kind) {
    switch (kind) {
        case AudioRoute::Kind::System:
            return "system";
        case AudioRoute::Kind::Microphone:
            return "microphone";
        case AudioRoute::Kind::Application:
            return "application";
    }
    return "system";
}
