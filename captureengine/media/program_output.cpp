#include "program_output.h"

#include <algorithm>

#include "common/logging/logging.h"

namespace ce::media {

std::string ChooseProgramOutput(const AudioConfig& source, const std::vector<ProgramSession>& sessions) {
    const ProgramSession* best = nullptr;
    const auto rank = [](const ProgramSession& session) { return (session.playing ? 2 : 0) + (session.defaultOutput ? 1 : 0); };
    for (const ProgramSession& session : sessions) {
        if (ce::platform::IsSessionOf(session, source.processName, source.processId) && (!best || rank(session) > rank(*best)))
            best = &session;
    }
    return best && !best->defaultOutput ? best->outputId : std::string();
}

void FindProgramOutputs(std::vector<AudioConfig>& sources) {
    const auto records = [](const AudioConfig& source) {
        return source.enabled && source.sourceType == AudioConfig::AppAudio;
    };
    if (std::none_of(sources.begin(), sources.end(), records))
        return;
    const std::vector<ProgramSession> sessions = ce::platform::ReadProgramSessions();
    for (AudioConfig& source : sources) {
        if (!records(source))
            continue;
        source.device = ChooseProgramOutput(source, sessions);
        if (!source.device.empty())
            LogInfo("[ProgramAudio] %s does not play on the default output but on %s",
                    source.processName.empty() ? ("process " + std::to_string(source.processId)).c_str()
                                               : source.processName.c_str(),
                    source.device.c_str());
    }
}

}  // namespace ce::media
