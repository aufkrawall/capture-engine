// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// libFuzzer harness for the game-manifest parsers in frontend/agent (llm-wiki/fuzzing.md, plan slice 1C item 6).
//
// Target: DiscoverSteamVdf, DiscoverEpicItem, DiscoverXml and DiscoverBattleNetProducts, which are the exact entry
// points the discovery agent calls. Every one of them reads a file a user-level process can rewrite - a VDF in a
// Steam library, a .item manifest, an XML manifest, Battle.net's product.db - so arbitrary bytes are the input the
// parsers have to hold on. The harness drives all four with the same buffer as well, because the agent sniffs a
// directory and cannot know beforehand which format it is looking at.
//
// The assertions are the properties the parsers promise: a refusal names a status and a byte inside the input, an
// acceptance carries non-empty values that are valid UTF-8, and the caps of the shared header hold no matter what the
// input said. A violation traps, which libFuzzer reports as a crash with the input that produced it.
//
// Built and run by build.py --run-fuzz; the sources it links are registered in FUZZ_TARGET_EXTRA_SOURCES and its seed
// corpus in FUZZ_TARGET_CORPUS (tools/build/build_fuzz.py).

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "frontend/agent/discovery_battlenet.h"
#include "frontend/agent/discovery_epic.h"
#include "frontend/agent/discovery_manifest.h"
#include "frontend/agent/discovery_vdf.h"
#include "frontend/agent/discovery_xml.h"
#include "frontend/webui/webui_json.h"

using namespace ce::frontend::agent;  // The harness is the agent's own consumer: the four entry points are unqualified.

namespace {

// A refusal has to point inside the input and name a status of the shared vocabulary; an acceptance has to be
// genuinely usable. Anything else is a bug the unit tests would have had to miss.
void CheckOutcome(const ManifestOutcome& outcome, size_t size) {
    if (outcome.offset > size) {
        __builtin_trap();
    }
    if (std::string_view(ManifestStatusName(outcome.status)) == std::string_view("unknown status")) {
        __builtin_trap();
    }
}

// The tree walk: names and values are UTF-8, no node is deeper or more frequent than the shared caps allow, and every
// text and attribute value stayed inside the string cap. The recursion is bounded by the parser's own depth cap.
size_t CheckNode(const XmlNode& node, size_t depth) {
    if (depth > kMaxManifestDepth || node.name.empty() || node.text.size() > kMaxManifestStringBytes) {
        __builtin_trap();
    }
    if (!ce::frontend::webui::IsValidUtf8(node.name) || !ce::frontend::webui::IsValidUtf8(node.text)) {
        __builtin_trap();
    }
    for (const XmlAttribute& attribute : node.attributes) {
        if (attribute.name.empty() || attribute.value.size() > kMaxManifestStringBytes ||
            !ce::frontend::webui::IsValidUtf8(attribute.value)) {
            __builtin_trap();
        }
    }
    size_t nodes = 1;
    for (const XmlNode& child : node.children) {
        nodes += CheckNode(child, depth + 1);
    }
    return nodes;
}

void CheckSteam(const std::string_view bytes) {
    const SteamDiscovery steam = DiscoverSteamVdf(bytes);
    CheckOutcome(steam.outcome, bytes.size());
    if (!steam.ok()) {
        return;
    }
    if (steam.kind == SteamManifestKind::None) {
        __builtin_trap();
    }
    if (steam.kind == SteamManifestKind::LibraryFolders && steam.library_paths.empty()) {
        __builtin_trap();
    }
    if (steam.kind == SteamManifestKind::AppManifest && steam.apps.size() != 1) {
        __builtin_trap();
    }
    for (const std::string& path : steam.library_paths) {
        if (path.empty() || !ce::frontend::webui::IsValidUtf8(path)) {
            __builtin_trap();
        }
    }
    for (const SteamApp& app : steam.apps) {
        if (app.app_id == 0 || !ce::frontend::webui::IsValidUtf8(app.name) ||
            !ce::frontend::webui::IsValidUtf8(app.install_dir)) {
            __builtin_trap();
        }
    }
}

void CheckEpic(const std::string_view bytes) {
    const EpicJournal journal = DiscoverEpicJournal(bytes);
    CheckOutcome(journal.outcome, bytes.size());
    const EpicDiscovery epic = DiscoverEpicItem(bytes);
    CheckOutcome(epic.outcome, bytes.size());
    if (!epic.ok()) {
        return;
    }
    if (epic.display_name.empty() && epic.install_location.empty() && epic.launch_executable.empty()) {
        __builtin_trap();
    }
    if (!ce::frontend::webui::IsValidUtf8(epic.display_name) ||
        !ce::frontend::webui::IsValidUtf8(epic.install_location) ||
        !ce::frontend::webui::IsValidUtf8(epic.launch_executable)) {
        __builtin_trap();
    }
}

void CheckXml(const std::string_view bytes) {
    const XmlDiscovery xml = DiscoverXml(bytes);
    CheckOutcome(xml.outcome, bytes.size());
    if (!xml.ok()) {
        return;
    }
    if (CheckNode(xml.root, 1) > kMaxManifestEntries) {
        __builtin_trap();
    }
}

void CheckBattleNet(const std::string_view bytes) {
    const BattleNetDiscovery battle_net = DiscoverBattleNetProducts(bytes);
    CheckOutcome(battle_net.outcome, bytes.size());
    if (!battle_net.ok()) {
        return;
    }
    if (battle_net.products.empty()) {
        __builtin_trap();
    }
    for (const BattleNetProduct& product : battle_net.products) {
        if (product.uid.empty() || product.install_path.empty() ||
            !ce::frontend::webui::IsValidUtf8(product.uid) ||
            !ce::frontend::webui::IsValidUtf8(product.install_path)) {
            __builtin_trap();
        }
    }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::string_view bytes(reinterpret_cast<const char*>(data), size);

    // The input cap is the one bound that must hold before anything else is looked at, so it is checked against every
    // parser instead of trusting each of them to have it.
    if (size > kMaxManifestBytes) {
        if (DiscoverSteamVdf(bytes).outcome.status != ManifestStatus::TooLarge ||
            DiscoverEpicItem(bytes).outcome.status != ManifestStatus::TooLarge ||
            DiscoverXml(bytes).outcome.status != ManifestStatus::TooLarge ||
            DiscoverBattleNetProducts(bytes).outcome.status != ManifestStatus::TooLarge) {
            __builtin_trap();
        }
        return 0;
    }

    CheckSteam(bytes);
    CheckEpic(bytes);
    CheckXml(bytes);
    CheckBattleNet(bytes);
    return 0;
}
