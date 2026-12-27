#pragma once

#include <cstdint>
#include <functional>
#include <map>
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

    // The encoded reports on `renderers` for one finished window, in their order. All of them carry the same sequence
    // number: a reader takes two reports for neighbours only when no window lies between them, however many games are
    // followed. Called once per window, also with no renderer at all.
    std::vector<uint64_t> Describe(const std::vector<uint32_t>& renderers, const Window& window);

private:
    // A generator loads when a game turns it on, so the modules are read again now and then.
    static constexpr uint32_t kWindowsPerModuleRead = 5;

    struct Loaded {
        uint32_t windowsUntilRead = 0;
        ce::renderer_output::Generator generator = ce::renderer_output::Generator::None;
    };
    ce::renderer_output::Generator GeneratorIn(uint32_t renderer);

    ReadModules readModules_;
    std::map<uint32_t, Loaded> loaded_;  // by renderer process ID, those of the last window
    uint32_t sequence_ = 0;
};

}  // namespace display_timing_presenters
