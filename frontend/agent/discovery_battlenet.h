// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The Battle.net product list reader (discovery_manifest.h holds the shared caps and the reason these parsers take
// bytes).
//
// Battle.net keeps the products it installed in `<ProgramData>/Battle.net/Agent/product.db`, a protobuf document with
// no published schema. This unit therefore reads the wire format itself, bounded like the other three parsers, and
// walks only the two fields the discovery agent needs per installed product. A record (top-level field 1) holds the
// install's uid in field 1, the product code in field 2 and its user settings in field 3, whose own field 1 is the
// install directory, written with forward slashes. Nothing else in the file is interpreted, so a schema change on Blizzard's side costs
// a product instead of producing a wrong path, and the plausibility checks on both values mean a random binary that
// happens to decode as a message is refused rather than reported as an installation.
//
// The reader supports the four wire types the format uses (varints, length-delimited payloads, fixed32 and fixed64)
// and refuses groups, which are the deprecated nesting of the format and appear nowhere in this file. A declared
// length is compared against the bytes actually left before a payload is copied, so a four-byte header cannot ask for
// a gigabyte.
//
// UTF-8 holds here where it applies: the container is binary by nature, so it is the two extracted strings that are
// validated, not the file. A record whose values are not valid UTF-8 is skipped.

#include <string>
#include <string_view>
#include <vector>

#include "frontend/agent/discovery_manifest.h"

namespace ce::frontend::agent {

struct BattleNetProduct {
    // The store's name for the install ("heroes", "battle.net", "agent"), printable ASCII as read from the record. The
    // launcher and its updater are records like every game's.
    std::string uid;
    // An absolute Windows directory, as read from the record.
    std::string install_path;
};

struct BattleNetDiscovery {
    ManifestOutcome outcome;
    std::vector<BattleNetProduct> products;

    bool ok() const { return outcome.ok(); }
};

// Parses a product.db. The outcome is a refusal when the bytes are not a protobuf message carrying at least one
// record with both a plausible uid and a plausible install directory.
BattleNetDiscovery DiscoverBattleNetProducts(std::string_view bytes);

}  // namespace ce::frontend::agent
