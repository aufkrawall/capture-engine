#pragma once

// Each output delivers its loopback later than the sound was played, by an amount of its own. This decides which outputs
// have to be measured for a configuration, and gives every source the delay of the output it hears.

#include <algorithm>
#include <map>
#include <string>
#include <vector>

#include "common/config/config.h"

namespace ce::media {

// A source whose delay is measured: it hears an output and the settings name no delay for it. Microphones have a timing
// of their own (mic_capture_latency_ms).
inline bool TakesMeasuredRenderLatency(const AudioConfig& source) {
    return source.enabled && source.sourceType != AudioConfig::Microphone && source.captureLatencyMs == 0.0f;
}

// The device text of the output a source hears; for a program, the one it plays on (program_output.h).
inline std::string OutputHeardBy(const AudioConfig& source) {
    return source.sourceType == AudioConfig::Microphone ? std::string() : source.device;
}

// The outputs to measure, each once. The default output comes first whenever anything is measured, because it stands in
// for an output that cannot be.
inline std::vector<std::string> OutputsToMeasure(const std::vector<AudioConfig>& sources) {
    std::vector<std::string> outputs;
    for (const AudioConfig& source : sources) {
        if (!TakesMeasuredRenderLatency(source))
            continue;
        if (outputs.empty())
            outputs.emplace_back();
        const std::string output = OutputHeardBy(source);
        if (std::find(outputs.begin(), outputs.end(), output) == outputs.end())
            outputs.push_back(output);
    }
    return outputs;
}

// Every start asks for the outputs again, because the default may be another device by now and one that is still the same
// costs nothing. Only what could not be measured is left alone until the recording is over: it would hold up a start that
// asks twice.
inline std::vector<std::string> OutputsToAskFor(const std::vector<AudioConfig>& sources,
                                                const std::map<std::string, double>& latencies) {
    std::vector<std::string> outputs = OutputsToMeasure(sources);
    std::erase_if(outputs, [&](const std::string& output) {
        const auto found = latencies.find(output);
        return found != latencies.end() && found->second <= 0.0;
    });
    return outputs;
}

// After a recording: a headset that was switched off or held by another program is tried again for the next one.
inline void ForgetUnmeasuredOutputs(std::map<std::string, double>& latencies) {
    std::erase_if(latencies, [](const auto& entry) { return entry.second <= 0.0; });
}

struct RenderLatencyResult {
    int measured = 0;   // sources that got their own output's delay
    int assumed = 0;    // sources that got the default output's instead
    int unknown = 0;    // sources without any
    float longestMs = 0.0f;
};

// `latencies`: milliseconds by device text; an output that could not be measured is absent or not positive.
inline RenderLatencyResult GiveRenderLatencies(std::vector<AudioConfig>& sources,
                                               const std::map<std::string, double>& latencies) {
    const auto known = [&](const std::string& output) {
        const auto found = latencies.find(output);
        return found != latencies.end() && found->second > 0.0 ? found->second : 0.0;
    };
    RenderLatencyResult result;
    for (AudioConfig& source : sources) {
        if (!TakesMeasuredRenderLatency(source))
            continue;
        const double own = known(OutputHeardBy(source));
        const double latency = own > 0.0 ? own : known("");
        ++(own > 0.0 ? result.measured : latency > 0.0 ? result.assumed : result.unknown);
        source.captureLatencyMs = static_cast<float>(latency);
        source.captureLatencyMeasured = true;
        result.longestMs = std::max(result.longestMs, source.captureLatencyMs);
    }
    return result;
}

}  // namespace ce::media
