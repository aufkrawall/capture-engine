#pragma once

#include <windows.h>

#include <string>
#include <string_view>
#include <vector>

// What CE found in the process it was put into, for a log that has to explain a missing overlay.

namespace ce::attach_report {

struct GraphicsModule {
    const char* name;
    bool fromWindows;
};

// "ddraw=game d3d9=game d3d12=windows"; "none" without any.
std::string Describe(const std::vector<GraphicsModule>& modules);

// One line: which graphics libraries are loaded, and whether each is Windows' own or one the game brought. Once per
// process, before CE creates anything of its own.
void LogGraphicsModules();

// A program the game started that CE does not attach to: a game that draws in a second process shows itself here. Only
// the file name is logged, never the command line, and each name once.
void NoteChildLaunch(std::string_view fileName, DWORD processId);

}  // namespace ce::attach_report
