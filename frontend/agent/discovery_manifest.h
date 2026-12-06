// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The shared vocabulary of the game-manifest parsers in frontend/agent (plan slice 1C, item 6).
//
// The agent finds installed games by reading the launcher metadata a store already wrote: Steam's VDF files, an
// Epic .item manifest, an XML manifest (EA installerdata, MicrosoftGame.config, AppxManifest) and Battle.net's
// product.db. All of them are files a user-level process can rewrite, so every parse here is a parse of untrusted
// bytes: a wrong manifest must never turn into a read outside the buffer, an allocation the file chose, or an
// entity expansion. The four parsers therefore share one set of caps and one refusal vocabulary, and a caller that
// gets anything but Ok treats the bytes as "not a manifest of that kind" rather than guessing.
//
// Every parser takes bytes and a length, never a path. That is the seam the discovery agent needs: the caller
// decides which file it opens, with which privileges and for which store, and the parser has no file system access,
// no process, no global state and no clock. It is also the seam a fuzz harness needs, because LLVMFuzzerTestOneInput
// hands over exactly a pointer and a length (tests/fuzz/fuzz_game_manifests.cpp, llm-wiki/fuzzing.md).
//
// All output is UTF-8. A text document that is not valid UTF-8 is refused rather than repaired, because a launcher
// writes UTF-8 and a byte sequence no store ever wrote is not worth converting into one it did. product.db is the
// single binary document here (its container is a protobuf, not text), so there the rule applies to the strings the
// walk extracts instead of to the whole file.

#include <cstddef>
#include <cstdint>

namespace ce::frontend::agent {

// Caps for one document, shared by all four formats. They are part of the contract rather than tunables: 2 MiB is
// far more than the largest launcher manifest either store writes (an appmanifest is under 4 KiB, an AppxManifest
// under 64 KiB), so a bigger file has already shown that it is not a game manifest.
inline constexpr size_t kMaxManifestBytes = 2u * 1024u * 1024u;

// Brace, element and message nesting. The deepest real manifest here is an AppxManifest at about eight levels, and
// a cap far below any stack limit means the tree the parsers build cannot be used to exhaust the agent's stack.
inline constexpr size_t kMaxManifestDepth = 16;

// Keys, elements, attributes and fields in one document. Together with the byte cap this bounds the parsed tree in
// memory without needing a second budget per format: every node costs one entry, and the name and the value it holds
// come out of the capped string budget below, so the tree stays a small multiple of the bytes it was built from rather
// than a size the input chose. A parser that keeps a node the others do not have (the XML reader's attributes) spends
// an entry for it too, which is what keeps this statement true.
inline constexpr size_t kMaxManifestEntries = 16384;

// One name, value or attribute. Long enough for an extended-length path (32767 bytes) only in part, which is
// deliberate: a 4 KiB path is a store path, a longer one is a malformed document, and either way the caller cannot
// be handed an unbounded string.
inline constexpr size_t kMaxManifestStringBytes = 4096;

// Why a document was refused. Every value other than Ok means "not a manifest of that kind"; the distinction exists
// for the log line and for the tests, not so that a caller can retry.
enum class ManifestStatus : uint8_t {
    Ok = 0,
    EmptyInput,       // zero bytes
    TooLarge,         // more than kMaxManifestBytes
    NotUtf8,          // text that is not valid UTF-8, never converted
    Malformed,        // the syntax of that format does not hold, truncated documents included
    LimitExceeded,    // one of the caps above was reached
    DoctypeRefused,   // an XML document that carried a DOCTYPE
    NotThisManifest,  // well-formed, but not the document this entry point was asked for
};

// The outcome of one parse. `offset` is the byte the parser stopped at, which is what makes a refusal in a field log
// actionable; it is always inside the buffer, including when the input ended early (it is then the size itself).
struct ManifestOutcome {
    ManifestStatus status = ManifestStatus::EmptyInput;
    size_t offset = 0;

    bool ok() const { return status == ManifestStatus::Ok; }
};

// A stable, human-readable name for the log line; never NULL.
inline const char* ManifestStatusName(ManifestStatus status) {
    switch (status) {
        case ManifestStatus::Ok:
            return "ok";
        case ManifestStatus::EmptyInput:
            return "empty input";
        case ManifestStatus::TooLarge:
            return "input too large";
        case ManifestStatus::NotUtf8:
            return "invalid UTF-8";
        case ManifestStatus::Malformed:
            return "malformed";
        case ManifestStatus::LimitExceeded:
            return "limit exceeded";
        case ManifestStatus::DoctypeRefused:
            return "DOCTYPE refused";
        case ManifestStatus::NotThisManifest:
            return "not this manifest";
    }
    return "unknown status";
}

}  // namespace ce::frontend::agent
