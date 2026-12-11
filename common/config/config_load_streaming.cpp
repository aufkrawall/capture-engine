#include "config_load_internal.h"

#include "live_stream_config.h"

void ApplyStreamingSettings(ConfigReader& reader, AppConfig& config) {
    // Everything but "enabled" is only read once streaming is on; the fields stay recognized keys
    // while it is off (the shipped template lists them).
    for (const char* key : {"service", "url", "server", "stream_key", "video_bitrate", "audio_bitrate", "max_fps",
                            "b_frames"}) {
        reader.Source().Declare("Streaming", key);
    }
    config.streaming = {};
    config.streaming.enabled = reader.GetBool("Streaming", "enabled", false);
    if (!config.streaming.enabled)
        return;

    ce::live_stream::ProfileSettings& settings = config.streaming.profile;
    settings.service = ce::live_stream::ParseService(reader.GetStr("Streaming", "service", "twitch"));
    settings.destination = reader.GetStr("Streaming", "url", "");
    if (settings.destination.empty())
        ce::live_stream::BuildLiveStreamTarget(reader.GetStr("Streaming", "server", ""),
                                               reader.GetStr("Streaming", "stream_key", ""), &settings.destination);
    settings.videoBitrateKbps = reader.GetBoundedInt("Streaming", "video_bitrate", 0, 0, 100000);
    settings.audioBitrateKbps = reader.GetBoundedInt("Streaming", "audio_bitrate", 0, 0, 320);
    settings.maximumFps = reader.GetBoundedInt("Streaming", "max_fps", 60, 1, 60);
    settings.bFrames = reader.GetBoundedInt("Streaming", "b_frames", 0, 0, 2);

    std::string error;
    if (!ce::live_stream::CanStream(config, &error)) {
        // The endpoint and key never appear in the message (they would reach the caller's UI).
        ReportConfigDiagnostic(ConfigDiagnosticKind::kInvalidValue, "Streaming", "",
                               "configuration rejected without exposing endpoint credentials: " + error);
        LogWarn("[LiveStream] Configuration rejected without exposing endpoint credentials: %s", error.c_str());
        return;
    }
    ConfigLogInfo("[LiveStream] Available service=%s endpoint=<redacted> maxFps=%d",
                  ce::live_stream::ServiceName(settings.service), settings.maximumFps);
}
