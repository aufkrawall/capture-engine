#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "common/ipc/renderer_output.h"
#include "display_timing_presenters.h"

// Which frame generator a game's separate renderer process has loaded, and the report the hook reads
// (common/ipc/renderer_output.h). A loaded generator is no proof that it generates: the hook decides that from the
// rates, and takes only the name from here.

namespace display_timing_presenters {

// `modules` are file names without folders, in any case.
ce::renderer_output::Generator GeneratorOf(const std::vector<std::string>& modules);

// The file names of a process's modules; empty when it cannot be asked.
std::vector<std::string> ReadModuleNames(uint32_t processId);

// Owned by the one thread that updates the targets.
class RendererReports {
public:
    using ReadModules = std::function<std::vector<std::string>(uint32_t)>;
    explicit RendererReports(ReadModules readModules = &ReadModuleNames) : readModules_(std::move(readModules)) {}

    // The encoded report on `renderer` for a finished window.
    uint64_t Describe(uint32_t renderer, const Window& window);

private:
    // A generator loads when a game turns it on, so the modules are read again now and then.
    static constexpr uint32_t kWindowsPerModuleRead = 5;

    ReadModules readModules_;
    uint32_t renderer_ = 0;
    uint32_t windowsUntilRead_ = 0;
    uint32_t sequence_ = 0;
    ce::renderer_output::Generator generator_ = ce::renderer_output::Generator::None;
};

}  // namespace display_timing_presenters
