#pragma once

// Which program plays on which output, as the Windows volume mixer lists it. Windows sends a program to the default
// output unless its user chose another one for it, in the mixer or in the program itself, and that can change while it
// runs.

#include <cstdint>
#include <string>
#include <vector>

namespace ce::platform {

// One program's share of one output.
struct ProgramSession {
    std::string program;     // executable name, UTF-8
    uint32_t processId = 0;
    std::string outputId;    // the endpoint's id, UTF-8
    bool defaultOutput = false;
    bool playing = false;    // it has a running stream right now
};

// What the volume mixer lists on the connected outputs; empty when Windows does not say. Takes a few milliseconds.
std::vector<ProgramSession> ReadProgramSessions();

// Whether `session` is of the program called `processName`, or of the process `processId` when there is no name.
bool IsSessionOf(const ProgramSession& session, const std::string& processName, uint32_t processId);

}  // namespace ce::platform
