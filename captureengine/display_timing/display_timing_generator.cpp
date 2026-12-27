#include "display_timing_generator.h"

#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <cctype>
#include <iterator>

#include "common/logging/logging.h"
#include "common/platform/module_enumeration.h"

namespace display_timing_presenters {
namespace {

using ce::renderer_output::Generator;

struct ModuleSign {
    const char* prefix;
    Generator generator;
    // The module exists only for frame generation. The others also upscale, or are loaded in case they are needed.
    bool generatesOnly;
};

constexpr ModuleSign kSigns[] = {
    {"nvngx_dlssg", Generator::Dlss, true},
    {"sl.dlss_g", Generator::Dlss, false},
    {"amd_fidelityfx_framegeneration", Generator::Fsr, true},
    {"ffx_framegeneration", Generator::Fsr, true},
    {"ffx_frameinterpolation", Generator::Fsr, true},
    {"amd_fidelityfx_dx12", Generator::Fsr, false},
    {"amd_fidelityfx_vk", Generator::Fsr, false},
    {"amd_fidelityfx_loader", Generator::Fsr, false},
    // The part of AMD's driver that FSR 4 runs in.
    {"amdxcffx", Generator::Fsr, false},
    {"libxess_fg", Generator::Xe, true},
};

const char* NameOf(Generator generator) {
    switch (generator) {
        case Generator::Dlss:
            return "DLSS";
        case Generator::Fsr:
            return "FSR";
        case Generator::Xe:
            return "XeSS";
        case Generator::Several:
            return "several";
        default:
            return "none";
    }
}

Generator Merge(Generator known, Generator added) {
    return known == Generator::None || known == added ? added : Generator::Several;
}

}  // namespace

Generator GeneratorOf(const std::vector<std::string>& modules) {
    Generator certain = Generator::None;
    Generator possible = Generator::None;
    for (std::string name : modules) {
        std::transform(name.begin(), name.end(), name.begin(),
                       [](unsigned char letter) { return static_cast<char>(std::tolower(letter)); });
        for (const ModuleSign& sign : kSigns) {
            if (name.rfind(sign.prefix, 0) != 0)
                continue;
            possible = Merge(possible, sign.generator);
            if (sign.generatesOnly)
                certain = Merge(certain, sign.generator);
        }
    }
    return certain != Generator::None ? certain : possible;
}

std::vector<std::string> ReadModuleNames(uint32_t processId) {
    std::vector<std::string> names;
    const HANDLE process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, processId);
    if (!process)
        return names;
    std::vector<HMODULE> modules;
    if (ce::EnumerateProcessModulesEx(process, LIST_MODULES_ALL, modules)) {
        names.reserve(modules.size());
        for (const HMODULE module : modules) {
            char name[MAX_PATH] = {};
            if (GetModuleBaseNameA(process, module, name, static_cast<DWORD>(std::size(name))) != 0)
                names.emplace_back(name);
        }
    }
    CloseHandle(process);
    return names;
}

Generator RendererReports::GeneratorIn(uint32_t renderer) {
    const auto [entry, newRenderer] = loaded_.try_emplace(renderer);
    Loaded& loaded = entry->second;
    if (loaded.windowsUntilRead == 0) {
        const std::vector<std::string> modules = readModules_(renderer);
        const Generator found = GeneratorOf(modules);
        if (newRenderer || found != loaded.generator)
            LogInfo("[DisplayTiming] Frame generators loaded in the renderer PID %u: %s (%zu modules read)", renderer,
                    NameOf(found), modules.size());
        loaded.generator = found;
        loaded.windowsUntilRead = kWindowsPerModuleRead;
    }
    return loaded.generator;
}

std::vector<uint64_t> RendererReports::Describe(const std::vector<uint32_t>& renderers, const Window& window) {
    std::erase_if(loaded_, [&renderers](const auto& known) {
        return std::find(renderers.begin(), renderers.end(), known.first) == renderers.end();
    });
    sequence_ = ce::renderer_output::NextSequence(sequence_);
    std::vector<uint64_t> reports;
    reports.reserve(renderers.size());
    for (const uint32_t renderer : renderers) {
        const uint64_t presents = window.PresentsOf(renderer);
        const uint64_t rate = window.durationMs == 0 ? 0 : presents * 1'000'000 / window.durationMs;
        reports.push_back(
            Encode(ce::renderer_output::Report{static_cast<uint32_t>(rate), GeneratorIn(renderer), sequence_}));
    }
    // Two overlays may follow one renderer, so its windows are counted here and not where it is asked about.
    for (auto& known : loaded_)
        --known.second.windowsUntilRead;
    return reports;
}

}  // namespace display_timing_presenters
