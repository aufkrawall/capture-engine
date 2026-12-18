#pragma once

// The output a recorded program plays on (common/platform/program_audio_sessions.h). A program recorded on a track of its
// own needs that output's delay, and its sound is timed against it.

#include <string>
#include <vector>

#include "common/config/config.h"
#include "common/platform/program_audio_sessions.h"

namespace ce::media {

using ce::platform::ProgramSession;

// The device text of the output `source`'s program plays on: an endpoint id, or empty for the default output, also when
// the program has none. Where it plays right now decides, then where it has played; the default output wins a tie.
std::string ChooseProgramOutput(const AudioConfig& source, const std::vector<ProgramSession>& sessions);

// Writes it into every program source, so that measuring, timing and recording all mean the same output.
void FindProgramOutputs(std::vector<AudioConfig>& sources);

}  // namespace ce::media
