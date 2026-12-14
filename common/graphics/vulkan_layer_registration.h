#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace ce::vulkan_layer {

enum class RegistrationMode {
    Auto,
    CurrentUser,
    AllUsers,
};

enum class RegistryRoot {
    CurrentUser,
    LocalMachine,
};

enum class RegistryView {
    Default,
    Registry32,
    Registry64,
};

// One architecture's layer. The manifest names the GATE library
// (hook/vulkan_layer/layer_gate.cpp), which the loader maps into every Vulkan
// process; the gate loads the full layer (`libraryPath`) from its own directory
// only for a process it admits. Both are staged side by side.
struct LayerManifest {
    std::filesystem::path manifestPath;
    std::filesystem::path libraryPath;
    std::filesystem::path gatePath;
    std::filesystem::path sourceManifestPath;
    std::filesystem::path sourceLibraryPath;
    std::filesystem::path sourceGatePath;
    std::wstring layerName;
    bool is32Bit = false;
    bool manifestExists = false;
    bool libraryExists = false;
    bool gateExists = false;

    bool IsUsable() const {
        return manifestExists && libraryExists && gateExists;
    }
};

struct RegistryTarget {
    RegistryRoot root = RegistryRoot::CurrentUser;
    RegistryView view = RegistryView::Default;
    std::vector<LayerManifest> manifests;
};

struct RegistrationPlan {
    std::filesystem::path baseDir;
    std::filesystem::path stagingDir;
    RegistrationMode requestedMode = RegistrationMode::Auto;
    RegistrationMode effectiveMode = RegistrationMode::CurrentUser;
    bool processElevated = false;
    std::vector<LayerManifest> manifests;
    std::vector<RegistryTarget> installTargets;
};

const char* ToString(RegistrationMode mode);
const char* ToString(RegistryRoot root);
const char* ToString(RegistryView view);

bool IsCurrentProcessElevated();
bool GetCurrentExecutableDirectory(std::filesystem::path* outDir);
bool ResolveDefaultStagingDirectory(RegistrationMode mode, std::filesystem::path* outDir);
std::filesystem::path ResolveInstallPreStagedDirectory(const std::filesystem::path& baseDir);
bool IsPreStagedDirectoryComplete(const std::filesystem::path& baseDir, const std::filesystem::path& candidateDir);

RegistrationPlan BuildRegistrationPlan(const std::filesystem::path& baseDir, RegistrationMode requestedMode,
                                       bool processElevated,
                                       const std::filesystem::path& explicitStagingDir = {});

std::string PathToUtf8ForLogging(const std::filesystem::path& path);

void LogRegistrationPlan(const RegistrationPlan& plan);

// Owned entries at one registry location that must be pruned: every value whose
// file name is a CaptureEngine layer manifest that this instance is not about to
// keep. Retained names are compared case-insensitively because they are Windows
// paths. Foreign implicit layers (Steam, OBS, RTSS, EOS, ...) are never returned,
// so pruning can never disturb another overlay's registration.
std::vector<std::wstring> SelectStaleOwnedEntries(const std::vector<std::wstring>& existingValueNames,
                                                  const std::vector<std::wstring>& retainedValueNames);

// One physical ImplicitLayers key the start-up repair prunes, the view it is
// opened through, and the CE entries this instance keeps registered in it.
struct RepairScope {
    RegistryRoot root = RegistryRoot::CurrentUser;
    RegistryView view = RegistryView::Default;
    std::vector<std::wstring> retainedValueNames;
};

// Each physical key exactly once. HKCU\Software is shared by the 32-bit and
// 64-bit registry views, so both HKCU install targets land in ONE key and its
// scope retains both architectures' entries; HKLM\Software is redirected, so its
// two views stay separate scopes that each retain only their own architecture.
std::vector<RepairScope> BuildRepairScopes(const RegistrationPlan& plan);
// Both HKLM ImplicitLayers views (64-bit and 32-bit) with no retained CE
// entries, leaving HKCU untouched so an unelevated host's live per-user
// registration survives when an elevated helper retires machine-wide leftovers.
std::vector<RepairScope> BuildHklmCleanupScopes();

bool RepairOwnedRegistrations(const RegistrationPlan& plan);
bool RemoveAllOwnedRegistrations(bool processElevated);
bool RemoveOwnedHklmRegistrations();
bool ApplyRegistrationPlan(const RegistrationPlan& plan, bool install);
bool CleanupStaleStagingDirectories(const RegistrationPlan& plan);
bool IsRegistrationActive(const RegistrationPlan& plan);

}  // namespace ce::vulkan_layer
