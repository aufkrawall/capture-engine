#pragma once

#include <cstddef>
#include <filesystem>

namespace ce::test {

// Code under test logs through CE's own writers, which append to <directory of the executable>\logs, run after run.
// Removes the *.log files an earlier run left there and returns how many. Only the first process of a test run
// removes anything: runMarkerVariable is set in the environment and inherited by the child processes (probes,
// death tests) that share the directory while their parent is still writing.
std::size_t ResetLogsOfEarlierTestRun(const std::filesystem::path& logsDirectory, const wchar_t* runMarkerVariable);

}  // namespace ce::test
