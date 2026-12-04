// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/webui/webui_asset_bundle.h"

#include <cstring>

namespace ce::frontend::webui {
namespace {

constexpr char kMagic[] = "CEWA1\n";
constexpr size_t kMagicLength = 6;

uint32_t ReadU32(std::string_view bytes, size_t offset) {
    return static_cast<uint32_t>(static_cast<uint8_t>(bytes[offset])) |
           (static_cast<uint32_t>(static_cast<uint8_t>(bytes[offset + 1])) << 8) |
           (static_cast<uint32_t>(static_cast<uint8_t>(bytes[offset + 2])) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(bytes[offset + 3])) << 24);
}

}  // namespace

bool IsSafeAssetPath(std::string_view path) {
    if (path.empty() || path.size() > 512)
        return false;
    if (path.front() == '/' || path.back() == '/')
        return false;
    if (path.find('\\') != std::string_view::npos || path.find('\0') != std::string_view::npos)
        return false;
    if (path.find('%') != std::string_view::npos)
        return false;
    // ".." as a whole segment, including the first and the last one.
    size_t offset = 0;
    while (offset <= path.size()) {
        const size_t slash = path.find('/', offset);
        const size_t end = slash == std::string_view::npos ? path.size() : slash;
        if (path.substr(offset, end - offset) == "..")
            return false;
        if (slash == std::string_view::npos)
            break;
        offset = slash + 1;
    }
    return true;
}

bool AssetBundle::Parse(std::string packed, std::string& error) {
    entries_.clear();
    storage_ = std::move(packed);
    parsed_ = false;
    if (storage_.size() < kMagicLength || std::memcmp(storage_.data(), kMagic, kMagicLength) != 0) {
        error = "asset bundle: bad magic";
        return false;
    }
    const std::string_view view(storage_);
    size_t offset = kMagicLength;
    if (view.size() < offset + 4) {
        error = "asset bundle: truncated count";
        return false;
    }
    const uint32_t count = ReadU32(view, offset);
    offset += 4;
    if (count == 0 || count > 4096) {
        error = "asset bundle: implausible entry count";
        return false;
    }
    entries_.reserve(count);
    for (uint32_t index = 0; index < count; ++index) {
        auto read_field = [&](std::string_view& out) {
            if (view.size() < offset + 4)
                return false;
            const uint32_t length = ReadU32(view, offset);
            offset += 4;
            if (view.size() < offset + length)
                return false;
            out = view.substr(offset, length);
            offset += length;
            return true;
        };
        AssetEntry entry;
        if (!read_field(entry.path) || !read_field(entry.content_type) || !read_field(entry.etag) ||
            !read_field(entry.bytes)) {
            error = "asset bundle: truncated entry";
            entries_.clear();
            return false;
        }
        if (!IsSafeAssetPath(entry.path)) {
            error = "asset bundle: unsafe path";
            entries_.clear();
            return false;
        }
        entries_.push_back(entry);
    }
    if (offset != view.size()) {
        error = "asset bundle: trailing bytes";
        entries_.clear();
        return false;
    }
    parsed_ = true;
    return true;
}

const AssetEntry* AssetBundle::Find(std::string_view path) const {
    if (!IsSafeAssetPath(path))
        return nullptr;
    for (const AssetEntry& entry : entries_) {
        if (entry.path == path)
            return &entry;
    }
    return nullptr;
}

}  // namespace ce::frontend::webui
