// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The packed web asset bundle and its lookup (llm-wiki/webui.md, slice 1A commit 7).
//
// `tools/build/pack_webui_assets.py` reads frontend/webui/assets/, content-hashes every file name, rewrites
// the references inside index.html and writes one binary bundle. The bundle ships as RCDATA in
// captureengine.exe and is decoded here into views over the resource bytes, so no asset is ever read from
// disk at runtime and the exe cannot run with half a UI.
//
// Bundle layout (little endian):
//   "CEWA1\n"
//   u32 count
//   count x { u32 path_len, path, u32 type_len, content_type, u32 etag_len, etag, u32 size, bytes }
// Paths are relative to the page root ("styles/app.1a2b.css"), lower case, '/'-separated.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ce::frontend::webui {

struct AssetEntry {
    std::string_view path;
    std::string_view content_type;
    std::string_view etag;  // the content hash in hex, quoted form built by the server
    std::string_view bytes;
};

class AssetBundle {
public:
    // Takes ownership of the packed bytes; `entry.path` and friends point into it.
    bool Parse(std::string packed, std::string& error);
    bool empty() const { return entries_.empty(); }
    size_t size() const { return entries_.size(); }
    const AssetEntry* Find(std::string_view path) const;
    const std::vector<AssetEntry>& entries() const { return entries_; }
    // True when the bundle was packed by the current packer version: a stale bundle is a build error, and
    // the fixture server reports it instead of serving a UI that does not match the code.
    bool parsed() const { return parsed_; }

private:
    std::string storage_;
    std::vector<AssetEntry> entries_;
    bool parsed_ = false;
};

// The index document, the one path every navigation lands on.
constexpr std::string_view kAssetIndexPath = "index.html";

// Rejects "", absolute paths, backslashes, any ".." segment and percent-encoded separators: the lookup is
// the last place where a traversal could be attempted, and it answers null instead of normalizing.
bool IsSafeAssetPath(std::string_view path);

}  // namespace ce::frontend::webui
