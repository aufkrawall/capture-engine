// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The audio sources and the [Profile.*] application overrides of the settings schema: which endpoint is
// recorded on which track, and what a game profile changes. Owner: config_load_audio.cpp (LoadAudio) and the
// profile parser in config_load.cpp (AddApplicationProfile).
//
// The loader expands four section families, and the schema names the family rather than every member:
// [SystemAudio.N] / [Microphone.N] with the legacy [Audio.N] spelling, and the compatibility [AppAudio.N].
// A profile is one family too: [Profile.<name>], with the legacy [App.<name>].
//
// Keys whose loader default is derived carry none here: a numbered source's default track is N+10 (N+20 for a
// microphone, N+2 for the legacy app-audio spelling) and a profile's default audio track follows its position,
// so no single text is true for the family.
#include "common/config/config_schema_entries.h"
#include "common/config/config_schema_internal.h"
#include "common/config/config_defaults.h"

namespace ce::config::detail {
namespace {

using namespace ce::config::defaults;

// The five codecs the audio path names; anything else reaches the muxer as a raw encoder name.
constexpr const char* kAudioCodecValues[] = {"aac", "alac", "flac", "opus", "pcm"};
constexpr const char* kWindowMatchValues[] = {"exact", "contains", "contains_or_class"};
constexpr const char* kDllInjectionValues[] = {"when_needed", "always", "never"};
constexpr const char* kInjectionModeValues[] = {"capture", "overlay", "none"};
constexpr const char* kLegacyInjectionValues[] = {"normal", "inject", "overlay", "none"};
constexpr const char* kVideoCaptureValues[] = {"inherit", "inject", "wgc", "dxgi_dup", "none"};

// The nine keys every audio source shares. `legacyAudioSection` marks the one source whose [Audio] spelling the
// loader also reads, key for key; the numbered families have no other legacy section.
std::vector<SchemaEntry> AudioSourceEntries(const char* section, const char* enabledDefault,
                                            const char* trackDefault, bool legacyAudioSection) {
    const uint32_t flags = kProfileOverridable | kAppliesLive;
    std::vector<SchemaEntry> entries;
    if (legacyAudioSection) {
        entries.push_back(WithAliases(
            Bool(section, "enabled", enabledDefault, flags), "Audio.enabled"));
        entries.push_back(WithAliases(Text(section, "device", kAudioDevice, flags), "Audio.device"));
        // A track list is 1..255 per entry; duplicates and invalid entries are dropped.
        entries.push_back(WithAliases(List(section, "track", trackDefault, flags), "Audio.track"));
        entries.push_back(
            WithAliases(Enum(section, "codec", kAudioCodec, kAudioCodecValues, flags), "Audio.codec"));
        entries.push_back(
            WithAliases(Int(section, "bitrate", kAudioBitrate, nullptr, nullptr, flags), "Audio.bitrate"));
        // default (48000 Hz), or any positive rate the endpoint can run.
        entries.push_back(WithAliases(Text(section, "sample_rate", kAudioSampleRate, flags), "Audio.sample_rate"));
        entries.push_back(WithAliases(Text(section, "bit_depth", kAudioBitDepth, flags), "Audio.bit_depth"));
        entries.push_back(WithAliases(Bool(section, "downmix", kAudioDownmix, flags), "Audio.downmix"));
        entries.push_back(WithAliases(
            Float(section, "capture_latency_ms", kAudioCaptureLatencyMs, nullptr, nullptr, flags),
            "Audio.capture_latency_ms"));
        return entries;
    }
    entries.push_back(Bool(section, "enabled", enabledDefault, flags));
    entries.push_back(Text(section, "device", kAudioDevice, flags));
    entries.push_back(List(section, "track", trackDefault, flags));
    entries.push_back(Enum(section, "codec", kAudioCodec, kAudioCodecValues, flags));
    entries.push_back(Int(section, "bitrate", kAudioBitrate, nullptr, nullptr, flags));
    entries.push_back(Text(section, "sample_rate", kAudioSampleRate, flags));
    entries.push_back(Text(section, "bit_depth", kAudioBitDepth, flags));
    entries.push_back(Bool(section, "downmix", kAudioDownmix, flags));
    entries.push_back(Float(section, "capture_latency_ms", kAudioCaptureLatencyMs, nullptr, nullptr, flags));
    return entries;
}

void Append(std::vector<SchemaEntry>* target, std::vector<SchemaEntry> entries) {
    target->insert(target->end(), entries.begin(), entries.end());
}

}  // namespace

std::vector<SchemaEntry> BuildAudioSchema() {
    std::vector<SchemaEntry> entries;

    // ---- [SystemAudio]: the default render endpoint, with [Audio] as its legacy section ----
    Append(&entries, AudioSourceEntries("SystemAudio", kAudioSystemEnabled, kAudioSystemTrack, true));

    // ---- [SystemAudio.N]: further render endpoints; [Audio.N] is the legacy spelling ----
    // enabled carries the empty text because a numbered section is only read when the key has a value: an
    // empty enabled is the one spelling that leaves the section exactly as absent.
    Append(&entries, AudioSourceEntries("SystemAudio.*", kAudioNumberedEnabled, nullptr, false));

    // ---- [Microphone]: the default input device ----
    Append(&entries, AudioSourceEntries("Microphone", kAudioMicrophoneEnabled, kAudioMicrophoneTrack, false));

    // ---- [Microphone.N]: further input devices ----
    Append(&entries, AudioSourceEntries("Microphone.*", kAudioMicrophoneEnabled, nullptr, false));

    // ---- [AppAudio.N]: the compatibility per-application loopback source ----
    entries.push_back(Bool("AppAudio.*", "enabled", kAudioNumberedEnabled));
    // A complete executable name or an image-path suffix, never an active-code-page round trip.
    entries.push_back(Text("AppAudio.*", "process", kAppAudioProcess));
    // An explicit process id wins over the name when it is not 0.
    entries.push_back(Int("AppAudio.*", "process_id", kAppAudioProcessId, "0", nullptr));
    entries.push_back(List("AppAudio.*", "track", nullptr));
    entries.push_back(Enum("AppAudio.*", "codec", kAudioCodec, kAudioCodecValues));
    entries.push_back(Int("AppAudio.*", "bitrate", kAudioBitrate, nullptr, nullptr));
    entries.push_back(Text("AppAudio.*", "sample_rate", kAudioSampleRate));
    entries.push_back(Text("AppAudio.*", "bit_depth", kAudioBitDepth));
    entries.push_back(Bool("AppAudio.*", "downmix", kAudioDownmix));
    entries.push_back(Float("AppAudio.*", "capture_latency_ms", kAudioCaptureLatencyMs, nullptr, nullptr));

    // ---- [Profile.*]: what one application changes ----
    // The selector is mandatory for injection and application audio; an empty one leaves the profile with no
    // target, which the loader reports like a missing one.
    entries.push_back(WithAliases(Text("Profile.*", "process", kProfileProcess, kGlobalOnly | kAntiCheatSensitive),
                                  "ProcessName"));
    entries.push_back(Text("Profile.*", "window_title", kProfileWindowTitle, kGlobalOnly));
    entries.push_back(Enum("Profile.*", "window_match", kProfileWindowMatch, kWindowMatchValues, kGlobalOnly));
    entries.push_back(Enum("Profile.*", "dll_injection", kProfileDllInjection, kDllInjectionValues,
                           kGlobalOnly | kAntiCheatSensitive));
    // The two older injection schemas: reading either one switches the profile to the legacy syntax, so an
    // absent key is not one of their values and neither key has a default here.
    entries.push_back(
        Enum("Profile.*", "injection_mode", nullptr, kInjectionModeValues, kGlobalOnly | kAntiCheatSensitive));
    entries.push_back(
        Enum("Profile.*", "injection", nullptr, kLegacyInjectionValues, kGlobalOnly | kAntiCheatSensitive));
    entries.push_back(Enum("Profile.*", "video_capture", kProfileVideoCapture, kVideoCaptureValues,
                           kGlobalOnly | kAntiCheatSensitive));
    // auto, primary, window, cursor, or id:<stable id>; the qualified Capture.monitor spelling means the same.
    entries.push_back(Text("Profile.*", "monitor", kProfileMonitor, kGlobalOnly));
    // The command that starts this profile's game. It belongs to the profile the way its selector does: there is no
    // global launch command it could override, so it carries no `profile` flag and the snapshot never reports it as an
    // override. Its text is open - any command line - and nothing validates or expands it.
    entries.push_back(Text("Profile.*", "launch", kProfileLaunch, kGlobalOnly));
    // The profile-local audio source: read literally, so it never inherits another profile's override.
    entries.push_back(Bool("Profile.*", "audio_enabled", kProfileAudioEnabled, kGlobalOnly));
    entries.push_back(List("Profile.*", "audio_track", nullptr, kGlobalOnly));
    entries.push_back(Enum("Profile.*", "audio_codec", kAudioCodec, kAudioCodecValues, kGlobalOnly));
    entries.push_back(Int("Profile.*", "audio_bitrate", kAudioBitrate, nullptr, nullptr, kGlobalOnly));
    entries.push_back(Text("Profile.*", "audio_sample_rate", kAudioSampleRate, kGlobalOnly));
    entries.push_back(Text("Profile.*", "audio_bit_depth", kAudioBitDepth, kGlobalOnly));
    entries.push_back(Bool("Profile.*", "audio_downmix", kAudioDownmix, kGlobalOnly));
    // Also the bare spelling of [AudioSync] audio_capture_latency_ms, which is documented and left as is.
    entries.push_back(
        Float("Profile.*", "audio_capture_latency_ms", kAudioCaptureLatencyMs, nullptr, nullptr, kGlobalOnly));

    return entries;
}

}  // namespace ce::config::detail
