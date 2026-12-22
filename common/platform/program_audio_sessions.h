#pragma once

// Which program plays on which output, as the Windows volume mixer lists it. Windows sends a program to the default
// output unless its user chose another one for it, in the mixer or in the program itself, and that can change while it
// runs.

#include <cstdint>
#include <string>
#include <vector>

namespace ce::platform {

// A running program.
struct ProgramImage {
    uint32_t processId = 0;
    std::string name;  // of its executable, UTF-8; empty when Windows does not say
    std::string path;  // of its executable, UTF-8; empty when Windows does not say
};

// The process and the running ones it was started by, itself first. Empty when it cannot be opened.
std::vector<ProgramImage> ReadProgramLine(uint32_t processId);

// One program's share of one output.
struct ProgramSession {
    std::string program;     // executable name, UTF-8
    uint32_t processId = 0;
    std::string outputId;    // the endpoint's id, UTF-8
    bool defaultOutput = false;
    bool playing = false;    // it has a running stream right now
    std::string path = {};                     // of the executable, UTF-8
    std::vector<ProgramImage> startedBy = {};  // the process that started it, then the one that started that, ...
};

// What the volume mixer lists on the connected outputs; empty when Windows does not say. Takes a few milliseconds.
std::vector<ProgramSession> ReadProgramSessions();

// Whether `session` belongs to what a recording of one program hears. `selector` is what the settings call the program: the
// name of its executable, or a path or the end of one (common/config/process_selector.h). Without one it is the process
// `processId`. A program's own capture hears the processes it started as well, so their sessions count too.
bool IsSessionOf(const ProgramSession& session, const std::string& selector, uint32_t processId);

}  // namespace ce::platform
