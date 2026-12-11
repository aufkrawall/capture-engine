#pragma once

#include <string>

namespace ce::live_stream {

enum class Service {
    kYouTube,
    kTwitch,
    kCustom,
    kInvalid,
};

struct ProfileSettings {
    Service service = Service::kInvalid;
    std::string destination;
    int videoBitrateKbps = 0;
    int audioBitrateKbps = 0;
    int maximumFps = 60;
    int bFrames = 0;
};

// [Streaming] as it is configured. It sits beside the recording settings and changes none of them: a stream start
// applies it to its own copy (SelectStreamOutput), so a recording always writes a file.
struct StreamingConfig {
    // Streaming is set up and offered. It starts nothing and does not change what a recording does.
    bool enabled = false;
    // Read only while enabled. The destination holds the stream key: never log, export or publish it.
    ProfileSettings profile;
};

}  // namespace ce::live_stream
