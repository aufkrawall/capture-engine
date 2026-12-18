#pragma once

// The output a program plays on. Windows sends every program to the default output unless its user chose another one
// for it, in the volume mixer or in the program itself. A program recorded on a track of its own needs that output's
// delay, and its sound is timed against it.

#include <cstdint>
#include <string>
#include <vector>

#include "common/config/config.h"

namespace ce::media {

// One program's share of one output, as the Windows volume mixer lists them.
struct ProgramSession {
    std::string program;     // executable name, UTF-8
    uint32_t processId = 0;
    std::string outputId;    // the endpoint's id, UTF-8
    bool defaultOutput = false;
    bool playing = false;    // it has a running stream right now
};

// What the volume mixer lists on the connected outputs; empty when Windows does not say.
std::vector<ProgramSession> ReadProgramSessions();

// The device text of the output `source`'s program plays on: an endpoint id, or empty for the default output, also when
// the program has none. Where it plays right now decides, then where it has played; the default output wins a tie.
std::string ChooseProgramOutput(const AudioConfig& source, const std::vector<ProgramSession>& sessions);

// Writes it into every program source, so that measuring, timing and recording all mean the same output.
void FindProgramOutputs(std::vector<AudioConfig>& sources);

}  // namespace ce::media
