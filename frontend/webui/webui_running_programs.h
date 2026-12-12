// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// Whether a program a game profile names is running right now. An add for a running game is honoured at once - the
// injector attaches to the running process - but whatever the game set up before that stays invisible to Capture
// Engine: a Vulkan game gets no Capture Engine Vulkan layer (it loads only when the game starts), and a colour space
// set before the attach cannot be read back (session 20261212_092059: the overlay said DX12, the HDR screenshot came
// out washed out). The Games page says so when it adds a running game.

#include <string>
#include <vector>

namespace ce::frontend::webui {

// `executable` is a profile's program: a full path, or a bare file name for a game known only by its process name.
// A full path matches only that file; a bare name matches any process of that name. Case-insensitive, like Windows.
bool ProgramMatchesProcessPath(const std::string& executable, const std::string& processPath);

// The full image paths (UTF-8) of the processes running now; a process whose image path this account cannot read
// is listed by its bare file name, which still matches a bare-name profile but never a full path.
std::vector<std::string> RunningProcessPaths();

// True when one of `processPaths` is `executable`.
bool IsProgramRunning(const std::string& executable, const std::vector<std::string>& processPaths);

}  // namespace ce::frontend::webui
