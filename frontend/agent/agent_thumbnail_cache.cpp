// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/agent/agent_thumbnail_cache.h"
#include "frontend/agent/agent_cache_folder.h"

#include <windows.h>
#include <objbase.h>
#include <shlobj.h>

#include <algorithm>
#include <cstdio>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ce::frontend::agent {
namespace {

// The two extensions an entry can carry, in the order a lookup tries them: PNG is what the shell's picture becomes and
// JPEG what a decoded frame becomes, and a lookup cannot know which one answered the earlier request.
constexpr std::string_view kExtensions[] = {"png", "jpeg"};
constexpr size_t kExtensionCount = 2;

// What every entry of this build starts with. It changes when the same key stands for another picture, so an entry of an
// earlier build is never answered: the first builds wrote the shell's picture at whatever size it came in, under a name
// that started with the volume serial.
constexpr std::string_view kEntryGeneration = "t2_";

// An entry of an earlier build: the first builds' own shape - 8, 16, 16 and 16 hex digits, the box, and one of the two
// extensions - and nothing else, so a file somebody else put into the folder is not taken for one.
bool IsSupersededName(std::wstring_view name) {
    size_t at = 0;
    for (const size_t digits : {size_t{8}, size_t{16}, size_t{16}, size_t{16}}) {
        for (size_t count = 0; count < digits; ++count, ++at) {
            if (at >= name.size() || !((name[at] >= L'0' && name[at] <= L'9') || (name[at] >= L'a' && name[at] <= L'f')))
                return false;
        }
        if (at >= name.size() || name[at] != L'_')
            return false;
        ++at;
    }
    const std::wstring_view rest = name.substr(at);
    const size_t dot = rest.find(L'.');
    if (dot == std::wstring_view::npos || rest.substr(0, dot).find_first_not_of(L"0123456789x") != std::wstring_view::npos)
        return false;
    return rest.substr(dot) == L".png" || rest.substr(dot) == L".jpeg";
}

// The file name of one entry. The key is written out rather than hashed: a name that says which file, which size and
// which time it describes is one a person can read in Explorer and one that cannot collide with another entry, and a
// hash would trade that for a few characters nobody needs. Only ASCII is written, so widening it cannot lose anything.
std::wstring FileNameFor(const ThumbnailKey& key, std::string_view extension) {
    char text[160] = {};
    std::snprintf(text, sizeof(text), "%.*s%08llx_%016llx_%016llx_%016llx_%ux%u.%.*s",
                  static_cast<int>(kEntryGeneration.size()), kEntryGeneration.data(),
                  static_cast<unsigned long long>(key.volume_serial & 0xFFFFFFFFull),
                  static_cast<unsigned long long>(key.file_index), static_cast<unsigned long long>(key.size_bytes),
                  static_cast<unsigned long long>(static_cast<uint64_t>(key.mtime_unix_ms)),
                  static_cast<unsigned>(key.box_width), static_cast<unsigned>(key.box_height),
                  static_cast<int>(extension.size()), extension.data());
    std::wstring name;
    name.reserve(sizeof(text));
    for (const char* character = text; *character != '\0'; ++character)
        name.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*character)));
    return name;
}

// A path inside `folder`, without doubling the separator of a drive root.
std::wstring Join(const std::wstring& folder, const std::wstring& name) {
    if (folder.empty())
        return name;
    std::wstring path = folder;
    if (path.back() != L'\\' && path.back() != L'/')
        path.push_back(L'\\');
    path.append(name);
    return path;
}

uint64_t SizeOf(const WIN32_FIND_DATAW& data) {
    return (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
}

bool WasWrittenAfter(const FILETIME& later, const FILETIME& earlier) {
    return CompareFileTime(&later, &earlier) > 0;
}

// One entry a sweep met.
struct SweepEntry {
    std::wstring path;
    uint64_t bytes = 0;
    FILETIME written = {};
};

}  // namespace

std::wstring DefaultThumbnailCacheRoot() {
    return DefaultWebUiCacheFolder(L"thumbs");
}

ThumbnailCache::ThumbnailCache(ThumbnailCacheOptions options)
    : root_(options.root.empty() ? DefaultThumbnailCacheRoot() : std::move(options.root)),
      max_bytes_(options.max_bytes == 0 ? kThumbnailCacheBytes : options.max_bytes),
      log_(std::move(options.log)) {}

bool ThumbnailCache::Prepare(std::string& why) {
    why.clear();
    if (prepared_)
        return true;
    if (root_.empty()) {
        why = "The thumbnail cache folder could not be named for this account.";
        return false;
    }
    // SHCreateDirectoryExW builds every missing level, so a fresh profile needs no step of its own. It answers
    // ERROR_ALREADY_EXISTS for a folder that is already there, which is the ordinary case.
    const int created = SHCreateDirectoryExW(nullptr, root_.c_str(), nullptr);
    if (created != ERROR_SUCCESS && created != ERROR_ALREADY_EXISTS && created != ERROR_FILE_EXISTS) {
        why = "The thumbnail cache folder could not be created (Win32 " + std::to_string(created) + ").";
        return false;
    }
    const DWORD attributes = GetFileAttributesW(root_.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
        (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        // A junction in place of the cache is refused rather than followed: the pictures would be written wherever it
        // points, and the route that serves them would be serving a folder nobody chose.
        why = "The thumbnail cache folder is not a folder this build writes pictures into.";
        return false;
    }
    prepared_ = true;
    // One pass at the start, so a folder that grew past the cap while the app was closed is corrected before the first
    // picture of this session is added to it.
    Sweep(std::wstring());
    return true;
}

std::wstring ThumbnailCache::PathFor(const ThumbnailKey& key, bool png) const {
    if (root_.empty())
        return {};
    return Join(root_, FileNameFor(key, png ? kExtensions[0] : kExtensions[1]));
}

bool ThumbnailCache::Find(const ThumbnailKey& key, std::wstring& path, uint64_t& bytes, bool& png) {
    bytes = 0;
    if (root_.empty())
        return false;
    for (size_t index = 0; index < kExtensionCount; ++index) {
        const std::wstring candidate = Join(root_, FileNameFor(key, kExtensions[index]));
        WIN32_FILE_ATTRIBUTE_DATA data = {};
        if (!GetFileAttributesExW(candidate.c_str(), GetFileExInfoStandard, &data))
            continue;
        if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
            continue;
        const uint64_t size = (static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow;
        if (size == 0 || size > kMaxThumbnailImageBytes)
            continue;
        // The touch is what the deletion order reads. It may fail - a file another program has open, a volume that
        // turned read-only - and that costs this entry its place in the order, never the answer.
        (void)Touch(candidate);
        path = candidate;
        bytes = size;
        png = index == 0;
        return true;
    }
    return false;
}

bool ThumbnailCache::Touch(const std::wstring& path) const {
    const HANDLE file = CreateFileW(path.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;
    FILETIME now = {};
    GetSystemTimeAsFileTime(&now);
    const bool touched = SetFileTime(file, nullptr, nullptr, &now) != FALSE;
    CloseHandle(file);
    return touched;
}

void ThumbnailCache::Commit(const std::wstring& path, uint64_t bytes) {
    estimate_bytes_ += bytes;
    if (estimate_bytes_ <= max_bytes_ && !truncated_)
        return;
    Sweep(path);
}

void ThumbnailCache::RememberNoPicture(const ThumbnailKey& key, int64_t now_ms) {
    std::erase_if(no_picture_, [&](const NoPicture& entry) { return entry.key == key || entry.until_ms <= now_ms; });
    if (no_picture_.size() >= kMaxNoPictureEntries)
        no_picture_.pop_front();
    no_picture_.push_back({key, now_ms + kNoPictureRetryMs});
}

bool ThumbnailCache::HasNoPicture(const ThumbnailKey& key, int64_t now_ms) const {
    return std::any_of(no_picture_.begin(), no_picture_.end(),
                       [&](const NoPicture& entry) { return entry.key == key && entry.until_ms > now_ms; });
}

void ThumbnailCache::Sweep(const std::wstring& keep) {
    std::vector<SweepEntry> entries;
    uint64_t total = 0;
    size_t superseded = 0;
    bool truncated = false;
    WIN32_FIND_DATAW data = {};
    const HANDLE search = FindFirstFileW(Join(root_, L"*").c_str(), &data);
    if (search != INVALID_HANDLE_VALUE) {
        do {
            if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
                continue;
            if (entries.size() >= kMaxThumbnailSweepEntries) {
                truncated = true;
                break;
            }
            SweepEntry entry;
            entry.path = Join(root_, data.cFileName);
            if (IsSupersededName(data.cFileName) && DeleteFileW(entry.path.c_str())) {
                ++superseded;
                continue;
            }
            entry.bytes = SizeOf(data);
            entry.written = data.ftLastWriteTime;
            total += entry.bytes;
            entries.push_back(std::move(entry));
        } while (FindNextFileW(search, &data) != FALSE);
        FindClose(search);
    }
    // A pass that met more entries than it examines cannot know the folder's size, so it makes room instead of
    // measuring it: the cap it aims for is half, which leaves the next store something to answer with.
    const uint64_t target = truncated ? max_bytes_ / 2 : max_bytes_;
    size_t removed = 0;
    size_t failed = 0;
    uint64_t freed = 0;
    if (total > target) {
        // Oldest first: the order a touch writes, so the file nobody asked for in the longest time is the one that
        // goes.
        std::sort(entries.begin(), entries.end(), [](const SweepEntry& left, const SweepEntry& right) {
            return WasWrittenAfter(right.written, left.written);
        });
        for (const SweepEntry& entry : entries) {
            if (total <= target)
                break;
            if (entry.path == keep)
                continue;
            if (DeleteFileW(entry.path.c_str())) {
                total -= entry.bytes;
                freed += entry.bytes;
                ++removed;
            } else {
                // Counted, never raised: a picture another program holds open is one this pass leaves behind, and the
                // page that asked for a thumbnail is not told about the tidy-up.
                ++failed;
            }
        }
    }
    // A pass that met more entries than it examines knows only a lower bound, so it reports the cap itself: the next
    // store then sweeps again, which is how a folder that grew past the entry bound is worked down over several stores.
    estimate_bytes_ = truncated ? max_bytes_ : total;
    truncated_ = truncated;
    if (superseded != 0 && log_)
        log_(0, "thumbnail cache: removed " + std::to_string(superseded) + " picture(s) of an earlier build");
    if (removed == 0 && failed == 0)
        return;
    if (log_) {
        std::string line = "thumbnail cache: removed " + std::to_string(removed) + " picture(s), " +
                           std::to_string(freed) + " bytes, " + std::to_string(estimate_bytes_) + " left";
        if (failed != 0)
            line += "; " + std::to_string(failed) + " could not be removed";
        if (truncated)
            line += "; the folder holds more entries than one pass examines";
        log_(failed != 0 || truncated ? 1 : 0, line);
    }
}

}  // namespace ce::frontend::agent
