#pragma once

#include <windows.h>

#include <cstddef>

#include "crash_stack_overflow_summary.h"

namespace ce::crash_stack {

// More than any real stack holds at the smallest x64 frame of a 1 MiB stack, enough for 75k-frame recursions on
// the 12 MiB stacks Unreal games use, and still a bounded walk inside the crash handler.
inline constexpr size_t kMaxOverflowWalkFrames = 262144;

// Unwinds a thread's stack from `context` with the images' own unwind data, x64 only (false elsewhere). Takes no
// loader lock and allocates nothing, and reads only inside the stack reservation that holds the context's RSP:
// a frame whose unwind would read outside it ends the walk instead (`*complete` false). `ownImageBase` names the
// image counted as CE's (the module that runs this code when 0).
bool WalkStack(const CONTEXT& context, size_t maxFrames, uintptr_t ownImageBase, OverflowFrameSummary* summary,
               bool* complete);

// One crash.log line: frame count, the repeating cycle at the fault, CE's share and the outermost frames, with
// each address as <image export name>+offset - the name the image was built with, read without the loader lock.
void FormatOverflowAttribution(const OverflowFrameSummary& summary, bool complete, char* out, size_t outSize);

// Formats the call chain of a fault this thread recorded earlier (crash_first_chance.h) as
// "stack(ce=N complete=0|1): a <- b <- c", the faulting instruction first. A process that dies of a fault
// terminates after the unwind, so its exit path has already overwritten the faulting frames; `window` holds
// the bytes at the context's RSP saved when the fault was raised, and only frames inside it are reported.
// Must run on the thread that faulted. False on x86 and when there is nothing to walk.
bool FormatRecordedStack(const CONTEXT& context, const void* window, size_t windowBytes, char* out, size_t outSize);

}  // namespace ce::crash_stack
