#pragma once

#include "ddraw_late_attach_policy.h"

// The process side of ddraw_late_attach_policy.h.

namespace ce::ddraw_late_attach {

// Read once, before CE creates any DirectDraw object of its own.
Facts GatherFacts(void* ddrawModule, bool higherLevelDevice, bool directDrawObserved, bool hadWindow);

// True once Probe was the answer in this process: the game's Direct3D 7 device is out of reach until it makes a new one.
bool AttachedLate();
// ddraw.dll is a wrapper from the game's folder.
bool UsesWrapper();
void Remember(const Facts& facts, Bootstrap choice);

// Hooks the tables a DirectDraw object's calls go through, on the calling thread. Nothing it creates reaches the screen.
void ProbeOnCurrentThread(const char* reason);

}  // namespace ce::ddraw_late_attach
