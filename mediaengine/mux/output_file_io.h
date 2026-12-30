// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// Positioned file access shared by the output sink and its local spool. Every call names its offset, so two threads
// can use two handles to the same file without agreeing on a file pointer.

#include <windows.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

#include "common/logging/log_privacy.h"

namespace ce::mux::file_io {

inline OVERLAPPED PositionOf(uint64_t offset) {
    OVERLAPPED position{};
    position.Offset = static_cast<DWORD>(offset & 0xFFFFFFFFu);
    position.OffsetHigh = static_cast<DWORD>(offset >> 32);
    return position;
}

// False with the Windows error in GetLastError().
inline bool WriteAllAt(HANDLE handle, uint64_t offset, const void* data, size_t size) {
    const auto* cursor = static_cast<const uint8_t*>(data);
    while (size > 0) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(size, 16u * 1024u * 1024u));
        OVERLAPPED position = PositionOf(offset);
        DWORD written = 0;
        if (!WriteFile(handle, cursor, chunk, &written, &position))
            return false;
        if (written != chunk) {
            SetLastError(ERROR_WRITE_FAULT);
            return false;
        }
        cursor += chunk;
        offset += chunk;
        size -= chunk;
    }
    return true;
}

enum class ReadResult {
    kComplete,
    kEndOfFile,  // the file ends in front of the requested bytes
    kFailed,     // the storage failed: says nothing about what the file holds
};

inline ReadResult ReadExactAt(HANDLE handle, uint64_t offset, void* data, size_t size) {
    auto* cursor = static_cast<uint8_t*>(data);
    while (size > 0) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(size, 16u * 1024u * 1024u));
        OVERLAPPED position = PositionOf(offset);
        DWORD got = 0;
        if (!ReadFile(handle, cursor, chunk, &got, &position))
            return GetLastError() == ERROR_HANDLE_EOF ? ReadResult::kEndOfFile : ReadResult::kFailed;
        if (got == 0)
            return ReadResult::kEndOfFile;
        cursor += got;
        offset += got;
        size -= got;
    }
    return ReadResult::kComplete;
}

inline bool SetFileSize(HANDLE handle, uint64_t size) {
    LARGE_INTEGER end{};
    end.QuadPart = static_cast<LONGLONG>(size);
    return SetFilePointerEx(handle, end, nullptr, FILE_BEGIN) && SetEndOfFile(handle);
}

inline std::string PathForLog(const std::filesystem::path& path) {
    const std::wstring wide = path.wstring();
    const int bytes =
        WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (bytes <= 0)
        return {};
    std::string utf8(static_cast<size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), utf8.data(), bytes, nullptr, nullptr);
    return ce::privacy::CollapsePathForLog(utf8);
}

}  // namespace ce::mux::file_io
