// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall

// The disk half of the ring: the validated `.rbuf` chunk format, the guard that owns a chunk file until its last
// reader is done, the free-space probe, and the stale-buffer sweep. Everything here works on whole GOP chunks, so a
// save can pin a handful of them and stream them back while the ring keeps buffering.

#include <windows.h>

#include "mediaengine/mux/replay_buffer_internal.h"

#include "common/logging/log_privacy.h"
#include "mediaengine/engine/mediaengine.h"

extern "C" {
#include <libavutil/intreadwrite.h>
}

#include <algorithm>
#include <cstring>
#include <string>
#include <system_error>
#include <vector>

namespace ce::mux {

namespace replay_detail {

namespace {

// header: 4 magic + 2 version + 2 flags + 4 pid + 4 session + 4 gop + 4 packet count + 8 pts + 8 start us + 8 bytes
constexpr size_t kChunkHeaderSize = 48;
// packet: stream index + flags + pts + dts + duration + side data count + payload size
constexpr size_t kChunkPacketHeaderSize = 40;
constexpr size_t kChunkSideDataHeaderSize = 8;
constexpr uint32_t kMaxChunkPacketCount = 4u * 1000u * 1000u;
constexpr size_t kMaxChunkSideDataEntries = 64;
// A single GOP of a 4K stream is a few MB; anything past this is a corrupt or foreign file, not a chunk of ours.
constexpr uint64_t kMaxChunkFileBytes = 512ull * 1024ull * 1024ull;
constexpr wchar_t kChunkNamePrefix[] = L"ce_replay_buf_p";
constexpr wchar_t kChunkNameExtension[] = L".rbuf";
constexpr wchar_t kChunkNameTempSuffix[] = L".tmp";

bool WriteAll(HANDLE handle, const uint8_t* data, size_t size) {
    size_t written = 0;
    while (written < size) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(size - written, 1u << 20));
        DWORD transferred = 0;
        if (!WriteFile(handle, data + written, chunk, &transferred, nullptr) || transferred == 0)
            return false;
        written += transferred;
    }
    return true;
}

bool ReadAll(HANDLE handle, uint8_t* data, size_t size) {
    size_t read = 0;
    while (read < size) {
        const DWORD chunk = static_cast<DWORD>(std::min<size_t>(size - read, 1u << 20));
        DWORD transferred = 0;
        if (!ReadFile(handle, data + read, chunk, &transferred, nullptr) || transferred == 0)
            return false;
        read += transferred;
    }
    return true;
}

bool ParseDigits(const std::wstring& text, size_t begin, size_t end, uint32_t* value) {
    if (!value || begin >= end || end > text.size())
        return false;
    uint64_t result = 0;
    for (size_t index = begin; index < end; ++index) {
        const wchar_t character = text[index];
        if (character < L'0' || character > L'9')
            return false;
        result = result * 10u + static_cast<uint64_t>(character - L'0');
        if (result > 0xFFFFFFFFull)
            return false;
    }
    *value = static_cast<uint32_t>(result);
    return true;
}

// `<prefix><pid>_s<session>_g<gop>.rbuf`, parsed field by field: only files this ring wrote are ever considered.
// A `.tmp` suffix is accepted too: a process that died between the write and the rename leaves one of those behind,
// and it is just as stale as a published chunk.
bool ParseChunkFileName(const std::wstring& name, uint32_t* processId) {
    const size_t prefixLength = (sizeof(kChunkNamePrefix) / sizeof(kChunkNamePrefix[0])) - 1;
    const size_t extensionLength = (sizeof(kChunkNameExtension) / sizeof(kChunkNameExtension[0])) - 1;
    std::wstring body = name;
    const size_t tempLength = (sizeof(kChunkNameTempSuffix) / sizeof(kChunkNameTempSuffix[0])) - 1;
    if (body.size() > tempLength && body.compare(body.size() - tempLength, tempLength, kChunkNameTempSuffix) == 0)
        body.resize(body.size() - tempLength);
    if (body.size() <= prefixLength + extensionLength)
        return false;
    if (body.compare(0, prefixLength, kChunkNamePrefix) != 0)
        return false;
    if (body.compare(body.size() - extensionLength, extensionLength, kChunkNameExtension) != 0)
        return false;
    const size_t bodyEnd = body.size() - extensionLength;
    const size_t pidEnd = body.find(L"_s", prefixLength);
    if (pidEnd == std::wstring::npos || pidEnd >= bodyEnd)
        return false;
    const size_t sessionStart = pidEnd + 2;
    const size_t sessionEnd = body.find(L"_g", sessionStart);
    if (sessionEnd == std::wstring::npos || sessionEnd >= bodyEnd)
        return false;
    const size_t gopStart = sessionEnd + 2;
    uint32_t parsedPid = 0;
    uint32_t parsedSession = 0;
    uint32_t parsedGop = 0;
    if (!ParseDigits(body, prefixLength, pidEnd, &parsedPid) ||
        !ParseDigits(body, sessionStart, sessionEnd, &parsedSession) ||
        !ParseDigits(body, gopStart, bodyEnd, &parsedGop))
        return false;
    if (processId)
        *processId = parsedPid;
    return true;
}

bool IsProcessAlive(uint32_t processId) {
    if (processId == 0)
        return false;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId);
    if (!process) {
        // Only a nonexistent process id is proof of death. Any other failure (another user, a protected game, a
        // transient condition) must keep the files: a live owner's chunks are in use.
        return GetLastError() != ERROR_INVALID_PARAMETER;
    }
    DWORD exitCode = 0;
    const bool queried = GetExitCodeProcess(process, &exitCode) != FALSE;
    CloseHandle(process);
    if (!queried)
        return true;  // unknown, so treat the owner as alive and keep its chunks
    return exitCode == STILL_ACTIVE;
}

}  // namespace

DiskChunkGuard::~DiskChunkGuard() {
    if (path.empty())
        return;
    if (DeleteFileW(path.c_str()))
        return;
    const DWORD error = GetLastError();
    if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND) {
        DLL_Log("[ReplayBuffer] WARN: temporary replay chunk could not be removed: %s error=%lu",
                LogPath(path).c_str(), error);
    }
}

void ChunkFileImage::Clear() {
    bytes.clear();
    packets.clear();
    gopId = 0;
    processId = 0;
    sessionId = 0;
    videoStartPts = AV_NOPTS_VALUE;
    videoStartUs = AV_NOPTS_VALUE;
    payloadBytes = 0;
}

std::filesystem::path ChunkFilePath(const std::filesystem::path& directory, uint32_t processId, uint32_t sessionId,
                                    uint32_t gopId) {
    if (directory.empty())
        return {};
    std::wstring name(kChunkNamePrefix);
    name += std::to_wstring(processId);
    name += L"_s";
    name += std::to_wstring(sessionId);
    name += L"_g";
    name += std::to_wstring(gopId);
    name += kChunkNameExtension;
    return directory / name;
}

bool WriteChunkFile(const std::filesystem::path& file, uint32_t processId, uint32_t sessionId, uint32_t gopId,
                    int64_t videoStartPts, int64_t videoStartUs, const std::vector<AVPacket*>& packets,
                    uint64_t* outBytes, std::string* detail) {
    if (file.empty()) {
        *detail = "no chunk path";
        return false;
    }
    if (packets.empty()) {
        *detail = "no packets";
        return false;
    }
    uint64_t payloadBytes = 0;
    uint64_t sideDataBytes = 0;
    for (const AVPacket* buffered : packets) {
        if (!buffered) {
            *detail = "packet without payload";
            return false;
        }
        payloadBytes += static_cast<uint64_t>(std::max(buffered->size, 0));
        for (int index = 0; index < buffered->side_data_elems; ++index) {
            const int sideSize = std::max(buffered->side_data[index].size, 0);
            sideDataBytes += kChunkSideDataHeaderSize + static_cast<uint64_t>(sideSize);
        }
    }
    const uint64_t totalBytes = kChunkHeaderSize + static_cast<uint64_t>(packets.size()) * kChunkPacketHeaderSize +
                                sideDataBytes + payloadBytes;
    if (totalBytes > kMaxChunkFileBytes) {
        *detail = "chunk too large";
        return false;
    }

    std::vector<uint8_t> bytes(static_cast<size_t>(totalBytes), 0);
    uint8_t* cursor = bytes.data();
    std::memcpy(cursor, kChunkMagic, sizeof(kChunkMagic));
    AV_WL16(cursor + 4, kChunkFormatVersion);
    AV_WL16(cursor + 6, 0);
    AV_WL32(cursor + 8, processId);
    AV_WL32(cursor + 12, sessionId);
    AV_WL32(cursor + 16, gopId);
    AV_WL32(cursor + 20, static_cast<uint32_t>(packets.size()));
    AV_WL64(cursor + 24, static_cast<uint64_t>(videoStartPts));
    AV_WL64(cursor + 32, static_cast<uint64_t>(videoStartUs));
    AV_WL64(cursor + 40, payloadBytes);
    cursor += kChunkHeaderSize;

    for (const AVPacket* buffered : packets) {
        const AVPacket& packet = *buffered;
        const int payloadSize = std::max(packet.size, 0);
        AV_WL32(cursor + 0, static_cast<uint32_t>(packet.stream_index));
        AV_WL32(cursor + 4, static_cast<uint32_t>(packet.flags));
        AV_WL64(cursor + 8, static_cast<uint64_t>(packet.pts));
        AV_WL64(cursor + 16, static_cast<uint64_t>(packet.dts));
        AV_WL64(cursor + 24, static_cast<uint64_t>(packet.duration));
        AV_WL32(cursor + 32, static_cast<uint32_t>(packet.side_data_elems));
        AV_WL32(cursor + 36, static_cast<uint32_t>(payloadSize));
        cursor += kChunkPacketHeaderSize;
        for (int index = 0; index < packet.side_data_elems; ++index) {
            const AVPacketSideData& sideData = packet.side_data[index];
            const int sideSize = std::max(sideData.size, 0);
            AV_WL32(cursor + 0, static_cast<uint32_t>(sideData.type));
            AV_WL32(cursor + 4, static_cast<uint32_t>(sideSize));
            cursor += kChunkSideDataHeaderSize;
            if (sideSize > 0 && sideData.data)
                std::memcpy(cursor, sideData.data, static_cast<size_t>(sideSize));
            cursor += static_cast<size_t>(sideSize);
        }
        if (payloadSize > 0 && packet.data)
            std::memcpy(cursor, packet.data, static_cast<size_t>(payloadSize));
        cursor += static_cast<size_t>(payloadSize);
    }

    // Written beside the final name and then renamed: a reader either sees a complete chunk or no chunk at all.
    std::filesystem::path temporary = file;
    temporary += L".tmp";
    HANDLE handle = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        *detail = "create error " + std::to_string(GetLastError());
        return false;
    }
    bool written = WriteAll(handle, bytes.data(), bytes.size());
    if (!CloseHandle(handle))
        written = false;
    if (!written) {
        const DWORD error = GetLastError();
        DeleteFileW(temporary.c_str());
        *detail = "write error " + std::to_string(error);
        return false;
    }
    if (!MoveFileExW(temporary.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD error = GetLastError();
        DeleteFileW(temporary.c_str());
        *detail = "rename error " + std::to_string(error);
        return false;
    }
    if (outBytes)
        *outBytes = bytes.size();
    return true;
}

// Runs on the packet-intake thread but outside the ring mutex: writing, flushing and renaming a chunk is exactly the
// work that must never block live buffering.
void WritePendingSeal(PendingChunkSeal& seal) {
    seal.written = false;
    seal.detail.clear();
    uint64_t bytes = 0;
    seal.written = WriteChunkFile(seal.file, seal.processId, seal.sessionId, seal.gopId, seal.videoStartPts,
                                  seal.videoStartUs, seal.packets, &bytes, &seal.detail);
    seal.bytes = seal.written ? bytes : 0;
}

bool LoadChunkFile(const std::filesystem::path& file, ChunkFileImage* image, std::string* detail) {
    if (!image) {
        *detail = "no image";
        return false;
    }
    image->Clear();
    HANDLE handle = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        *detail = "open error " + std::to_string(GetLastError());
        return false;
    }
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(handle, &size) || size.QuadPart <= 0 ||
        static_cast<uint64_t>(size.QuadPart) > kMaxChunkFileBytes) {
        CloseHandle(handle);
        *detail = "unusable chunk size";
        return false;
    }
    image->bytes.resize(static_cast<size_t>(size.QuadPart));
    const bool read = ReadAll(handle, image->bytes.data(), image->bytes.size());
    CloseHandle(handle);
    if (!read) {
        *detail = "read error";
        image->Clear();
        return false;
    }

    const uint8_t* data = image->bytes.data();
    const size_t total = image->bytes.size();
    if (total < kChunkHeaderSize || std::memcmp(data, kChunkMagic, sizeof(kChunkMagic)) != 0) {
        *detail = "bad chunk magic";
        image->Clear();
        return false;
    }
    const uint16_t version = AV_RL16(data + 4);
    if (version != kChunkFormatVersion) {
        *detail = "unsupported chunk version " + std::to_string(version);
        image->Clear();
        return false;
    }
    image->processId = AV_RL32(data + 8);
    image->sessionId = AV_RL32(data + 12);
    image->gopId = AV_RL32(data + 16);
    const uint32_t packetCount = AV_RL32(data + 20);
    image->videoStartPts = static_cast<int64_t>(AV_RL64(data + 24));
    image->videoStartUs = static_cast<int64_t>(AV_RL64(data + 32));
    const uint64_t payloadBytes = AV_RL64(data + 40);
    // Bounded by what the file can physically hold: a corrupt count must never reserve a huge vector up front.
    const uint32_t packetsFitInFile = static_cast<uint32_t>(
        std::min<uint64_t>((total - kChunkHeaderSize) / kChunkPacketHeaderSize, kMaxChunkPacketCount));
    if (packetCount == 0 || packetCount > packetsFitInFile) {
        *detail = "bad packet count " + std::to_string(packetCount);
        image->Clear();
        return false;
    }

    size_t offset = kChunkHeaderSize;
    uint64_t payloadSeen = 0;
    image->packets.reserve(packetCount);
    for (uint32_t index = 0; index < packetCount; ++index) {
        if (offset + kChunkPacketHeaderSize > total) {
            *detail = "truncated packet header";
            image->Clear();
            return false;
        }
        ChunkPacketRecord record;
        record.streamIndex = static_cast<int>(AV_RL32(data + offset + 0));
        record.flags = static_cast<int>(AV_RL32(data + offset + 4));
        record.pts = static_cast<int64_t>(AV_RL64(data + offset + 8));
        record.dts = static_cast<int64_t>(AV_RL64(data + offset + 16));
        record.duration = static_cast<int64_t>(AV_RL64(data + offset + 24));
        const uint32_t sideDataCount = AV_RL32(data + offset + 32);
        record.size = static_cast<int>(AV_RL32(data + offset + 36));
        offset += kChunkPacketHeaderSize;
        if (sideDataCount > kMaxChunkSideDataEntries || record.size < 0) {
            *detail = "bad packet record";
            image->Clear();
            return false;
        }
        for (uint32_t side = 0; side < sideDataCount; ++side) {
            if (offset + kChunkSideDataHeaderSize > total) {
                *detail = "truncated side data header";
                image->Clear();
                return false;
            }
            ChunkSideData sideData;
            sideData.type = static_cast<int>(AV_RL32(data + offset + 0));
            const uint32_t sideSize = AV_RL32(data + offset + 4);
            offset += kChunkSideDataHeaderSize;
            if (sideSize > 0) {
                if (offset + sideSize > total) {
                    *detail = "truncated side data";
                    image->Clear();
                    return false;
                }
                sideData.data.assign(data + offset, data + offset + sideSize);
                offset += sideSize;
            }
            record.sideData.push_back(std::move(sideData));
        }
        if (offset + static_cast<size_t>(record.size) > total) {
            *detail = "truncated payload";
            image->Clear();
            return false;
        }
        record.payloadOffset = offset;
        offset += static_cast<size_t>(record.size);
        payloadSeen += static_cast<uint64_t>(record.size);
        image->packets.push_back(std::move(record));
    }
    if (offset != total) {
        *detail = "trailing bytes";
        image->Clear();
        return false;
    }
    if (payloadSeen != payloadBytes) {
        *detail = "payload size mismatch";
        image->Clear();
        return false;
    }
    image->payloadBytes = payloadBytes;
    return true;
}

bool QueryFreeBytes(const std::filesystem::path& directory, uint64_t* freeBytes) {
    if (!freeBytes || directory.empty())
        return false;
    ULARGE_INTEGER available{};
    if (!GetDiskFreeSpaceExW(directory.c_str(), &available, nullptr, nullptr)) {
        const std::filesystem::path root = directory.root_path();
        if (root.empty() || !GetDiskFreeSpaceExW(root.c_str(), &available, nullptr, nullptr))
            return false;
    }
    *freeBytes = available.QuadPart;
    return true;
}

std::filesystem::path DefaultDiskBufferDirectory() {
    wchar_t temporary[MAX_PATH + 1] = {};
    const DWORD length = GetTempPathW(MAX_PATH, temporary);
    std::filesystem::path root;
    if (length > 0 && length <= MAX_PATH) {
        root = std::filesystem::path(std::wstring(temporary, length));
    } else {
        std::error_code error;
        root = std::filesystem::temp_directory_path(error);
        if (error)
            return {};
    }
    if (root.empty())
        return {};
    return root / L"CaptureEngine" / L"replay_buffer";
}

uint32_t CleanupStaleDiskBuffersIn(const std::filesystem::path& directory) {
    if (directory.empty())
        return 0;
    std::error_code error;
    // Never create the directory here: this sweep only ever removes, and an absent buffer directory is clean.
    if (!std::filesystem::is_directory(directory, error))
        return 0;
    std::filesystem::directory_iterator iterator(directory, std::filesystem::directory_options::skip_permission_denied,
                                                 error);
    if (error)
        return 0;
    const uint32_t ownProcessId = GetCurrentProcessId();
    uint32_t removed = 0;
    for (const std::filesystem::directory_entry& entry : iterator) {
        std::error_code entryError;
        if (!entry.is_regular_file(entryError))
            continue;
        uint32_t processId = 0;
        if (!ParseChunkFileName(entry.path().filename().wstring(), &processId))
            continue;
        if (processId == ownProcessId || IsProcessAlive(processId))
            continue;
        if (DeleteFileW(entry.path().c_str())) {
            ++removed;
            DLL_Log("[ReplayBuffer] removed_stale_chunk file=%s owner_pid=%u",
                    LogPath(entry.path()).c_str(), processId);
        } else {
            DLL_Log("[ReplayBuffer] WARN: stale replay chunk could not be removed: %s owner_pid=%u error=%lu",
                    LogPath(entry.path()).c_str(), processId, GetLastError());
        }
    }
    return removed;
}

}  // namespace replay_detail

}  // namespace ce::mux
