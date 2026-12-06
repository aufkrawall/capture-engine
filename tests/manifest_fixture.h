#pragma once

// Loads a game-manifest fixture from tests/fixtures/manifests for the four discovery parser suites.
//
// The fixtures are files rather than string literals because three of them are binary (Battle.net's product.db and the
// two containers whose bytes are deliberately not text) and because a fixture the fuzz corpus also seeds has to exist
// as bytes exactly once. The directory is resolved against the working directory the unit tests start in, which is
// the project root - the same base tests/source_fragment_reader.h uses to find product sources.

#include <fstream>
#include <iterator>
#include <string>

namespace ce::test_manifest {

inline std::string FixturePath(const std::string& name) {
    return "tests/fixtures/manifests/" + name;
}

// The bytes of that fixture, or an empty string when it could not be read. A caller asserts on the size so a missing
// fixture fails the test instead of quietly asserting nothing.
inline std::string LoadFixture(const std::string& name) {
    std::ifstream stream(FixturePath(name), std::ios::binary);
    if (!stream.good()) {
        return {};
    }
    return std::string((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
}

}  // namespace ce::test_manifest
