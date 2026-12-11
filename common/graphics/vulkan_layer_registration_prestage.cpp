// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

#include "vulkan_layer_registration.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include "common/platform/build_identity.h"
#include "vulkan_layer_host_directory.h"
#include "vulkan_layer_identity.h"
#include "vulkan_layer_registration_registry.h"

namespace ce::vulkan_layer {
namespace {

bool IsRegularFile(const std::filesystem::path& path) {
    std::error_code ec;
    return std::filesystem::is_regular_file(path, ec);
}

bool ReadSmallTextFile(const std::filesystem::path& path, std::string* out) {
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;
    out->assign((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return true;
}

bool FileSizesMatch(const std::filesystem::path& source, const std::filesystem::path& target) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(source, ec) || !std::filesystem::is_regular_file(target, ec))
        return false;
    const auto srcSize = std::filesystem::file_size(source, ec);
    if (ec)
        return false;
    const auto dstSize = std::filesystem::file_size(target, ec);
    return !ec && srcSize == dstSize;
}

struct ArchSpec {
    const wchar_t* manifestName;
    const wchar_t* libraryName;
    const wchar_t* gateName;
    const char* layerBaseName;
    const char* gateNameUtf8;
};

constexpr ArchSpec kArchSpecs[] = {
    {ce::vulkan_layer_identity::kManifest64FileName, ce::vulkan_layer_identity::kLibrary64FileName,
     ce::vulkan_layer_identity::kGate64FileName, ce::vulkan_layer_identity::kLayer64BaseName,
     ce::vulkan_layer_identity::kGate64FileNameUtf8},
    {ce::vulkan_layer_identity::kManifest32FileName, ce::vulkan_layer_identity::kLibrary32FileName,
     ce::vulkan_layer_identity::kGate32FileName, ce::vulkan_layer_identity::kLayer32BaseName,
     ce::vulkan_layer_identity::kGate32FileNameUtf8},
};

}  // namespace

std::filesystem::path ResolveInstallPreStagedDirectory(const std::filesystem::path& baseDir) {
    if (baseDir.empty())
        return {};
    const std::wstring buildFolder = L"b" + std::to_wstring(GetCurrentBuildNumber());
    return baseDir / ce::vulkan_layer_identity::kInstallStagingSubdirectory / buildFolder;
}

bool IsPreStagedDirectoryComplete(const std::filesystem::path& baseDir, const std::filesystem::path& candidateDir) {
    if (baseDir.empty() || candidateDir.empty() || candidateDir == baseDir)
        return false;
    std::error_code ec;
    if (!std::filesystem::is_directory(candidateDir, ec))
        return false;

    const uint32_t buildNumber = GetCurrentBuildNumber();
    const std::string buildSuffix = "_b" + std::to_string(buildNumber);
    size_t usableCount = 0;
    for (const ArchSpec& spec : kArchSpecs) {
        const std::filesystem::path srcLibrary = baseDir / spec.libraryName;
        const std::filesystem::path srcGate = baseDir / spec.gateName;
        if (!IsRegularFile(srcLibrary) || !IsRegularFile(srcGate))
            continue;
        ++usableCount;
        if (!FileSizesMatch(srcLibrary, candidateDir / spec.libraryName) ||
            !FileSizesMatch(srcGate, candidateDir / spec.gateName))
            return false;
        std::string existingManifest;
        if (!ReadSmallTextFile(candidateDir / spec.manifestName, &existingManifest))
            return false;
        const std::string expectedManifest = ce::vulkan_layer_identity::BuildStagedManifestJson(
            std::string(spec.layerBaseName) + buildSuffix, spec.gateNameUtf8, buildNumber);
        if (existingManifest != expectedManifest)
            return false;
    }
    if (usableCount == 0)
        return false;

    std::filesystem::path hostDirectory = std::filesystem::absolute(baseDir, ec);
    if (ec)
        hostDirectory = baseDir;
    const std::string expectedPointer =
        ce::vulkan_layer_host_directory::Serialize(hostDirectory.lexically_normal().wstring());
    if (expectedPointer.empty())
        return false;
    std::string existingPointer;
    if (!ReadSmallTextFile(candidateDir / ce::vulkan_layer_host_directory::kPointerFileName, &existingPointer))
        return false;
    return ce::vulkan_layer_host_directory::EqualsIgnoreCaseAscii(
        ce::vulkan_layer_host_directory::Parse(existingPointer),
        ce::vulkan_layer_host_directory::Parse(expectedPointer));
}

}  // namespace ce::vulkan_layer
