// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// Reading back a file the desktop-user agent wrote into one of its cache folders (agent_cache_folder.h).
//
// The thumbnail and the media segment routes hand the agent a request, and the agent answers with the path of the file
// it wrote and its byte count. This process may be elevated, so the path on the wire is never trusted as it stands: a
// compromised agent, or a link somebody planted in the user-writable cache folder, would otherwise make an elevated
// process read any file the administrator can (invariant 3). One function owns the whole proof, so both routes apply the
// same one:
//
//   - the spelling is a plain drive-letter path with no alternate data stream and no device component;
//   - the open uses FILE_FLAG_OPEN_REPARSE_POINT and refuses any handle carrying FILE_ATTRIBUTE_REPARSE_POINT, so a
//     link planted at the leaf is never traversed before rejection;
//   - the kernel's own name for the opened handle (GetFinalPathNameByHandleW, which resolves any ancestor junction on
//     the way) lies inside the cache folder this process computes for itself;
//   - the handle names a file with exactly one link, so a hard link in the cache folder to a file elsewhere is refused
//     like a symbolic one: its final name would otherwise be the planted name;
//   - its size is the count the agent promised, not zero, and within the route's own bound - a reply that disagrees
//     with the file is one this build cannot serve, and a route that trusted the number would size a buffer from it.

#include <cstdint>
#include <string>

namespace ce::frontend::webui {

enum class AgentCacheRead {
    Ok,
    Unopenable,    // not a plain drive-letter path, or the file could not be opened
    Outside,       // not inside the cache folder, a reparse point, a directory, or has more than one link
    SizeMismatch,  // empty, over the bound, or not the count the agent promised
    ReadFailed     // the read stopped short of the promised size
};

// Reads `path` into `bytes` when it is a file the agent wrote inside `cache_root`, as the list above defines. `bytes` is
// left empty on every answer but Ok. An empty `cache_root` admits nothing.
AgentCacheRead ReadAgentCacheFile(const std::wstring& path, const std::wstring& cache_root, uint64_t promised,
                                  uint64_t max_bytes, std::string& bytes);

// True for a plain drive-letter path: a drive letter, a colon, a separator, no colon after the drive (a `name:stream`
// is an alternate data stream) and no component Win32 resolves to a device.
bool IsOpenableAgentPath(const std::wstring& path);

// A stable token for each answer, for the route's log line.
const char* AgentCacheReadName(AgentCacheRead read);

}  // namespace ce::frontend::webui
