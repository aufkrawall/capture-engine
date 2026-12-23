// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The agent's thumbnail cache (llm-wiki/webui.md, "Library"; plan slice 2 item 4).
//
// One folder, one entry per (file, box) pair, and a cap that makes the folder a cache rather than a second copy of the
// person's recordings. Four rules, and each is a line here rather than a comment somewhere else:
//
//   - the key is the file's own identity: the volume serial and the file index the kernel reports for the opened
//     handle, the file's size, its last write time in Unix milliseconds and the box that was asked for. A recording
//     that was re-written in place - the same name, another recording inside it - has another index, another size or
//     another time, so the picture cached for the old bytes is never answered for the new ones. Nothing in the key is a
//     name the page sent, so a rename does not lose the entry and a name reused by a different file cannot answer it.
//   - the cap is 256 MiB, enforced by deletion: the file that has gone longest without being asked for goes first,
//   which
//     is why a hit touches its own last write time. A deletion that fails is counted and skipped, never raised: the
//     cache is derived data, and a tidy-up that cannot run must not turn into a failed page.
//   - the folder is `%LOCALAPPDATA%\CaptureEngine\webui_cache\thumbs` of the account the agent runs as - the desktop
//     user - so the pictures are that person's own files, in the folder their other application data lives in. It is
//     created on first use; a folder that cannot be created is an answer the page words, not an exception.
//   - one entry is exactly one image: PNG or JPEG, named after the key so two builds that agree on the key agree on the
//     file, and with no index file, no lock and no journal. Two agents never share a folder - the tray starts one per
//     session - and a session's own requests are answered one at a time, so a reader never sees a half-written picture
//     of its own making.

#include <cstdint>
#include <deque>
#include <functional>
#include <string>

namespace ce::frontend::agent {

// The cap this cache enforces, and the largest single image it will store: a 640-pixel PNG of a busy frame is a few
// hundred kilobytes, so this is a bound the encoder cannot reach rather than one it meets. The route that serves these
// files holds the same bound, and webui_thumbnail_api.h asserts the two agree.
constexpr uint64_t kThumbnailCacheBytes = 256ull * 1024ull * 1024ull;
constexpr uint64_t kMaxThumbnailImageBytes = 2ull * 1024ull * 1024ull;
// The entries one deletion pass examines. A cache of 256 MiB holds several thousand pictures of this size, so this
// covers it; a folder that grew past it is swept down to half the cap instead, and the pass that follows continues the work.
constexpr size_t kMaxThumbnailSweepEntries = 32768;
// How long a file that gave no picture is not tried again, and how many such files are remembered. The memory is this
// process's alone and is keyed like a picture, so a file that changes is tried at once; the time bounds how long a
// passing failure (a share that hiccupped under the decoder) can cost a tile its picture.
constexpr int64_t kNoPictureRetryMs = 10 * 60 * 1000;
constexpr size_t kMaxNoPictureEntries = 1024;

// `%LOCALAPPDATA%\CaptureEngine\webui_cache\thumbs` for the account this process runs as, or empty when that folder
// cannot be named. Empty is not a failure here: the caller refuses with a sentence, and the route that serves these
// files computes the same folder so it can prove a path it was handed is one of its own.
std::wstring DefaultThumbnailCacheRoot();

// What one cached picture is keyed by.
struct ThumbnailKey {
    uint64_t volume_serial = 0;
    uint64_t file_index = 0;
    uint64_t size_bytes = 0;
    int64_t mtime_unix_ms = 0;
    uint32_t box_width = 0;
    uint32_t box_height = 0;

    bool operator==(const ThumbnailKey&) const = default;
};

struct ThumbnailCacheOptions {
    // Empty selects DefaultThumbnailCacheRoot().
    std::wstring root;
    uint64_t max_bytes = kThumbnailCacheBytes;
    // One complete line per sweep, the agent's own sink (0 info, 1 warning, 2 error).
    std::function<void(int32_t, const std::string&)> log;
};

class ThumbnailCache {
public:
    explicit ThumbnailCache(ThumbnailCacheOptions options);
    ThumbnailCache(const ThumbnailCache&) = delete;
    ThumbnailCache& operator=(const ThumbnailCache&) = delete;

    // Creates the folder, or answers false with the sentence the page shows. Idempotent: the second call is one
    // attribute read.
    bool Prepare(std::string& why);
    // The cached picture for `key`, when it is there: its path, its size on disk and which of the two encodings it is.
    // A hit makes the entry the newest, which is what makes the deletion order a least-recently-used order.
    bool Find(const ThumbnailKey& key, std::wstring& path, uint64_t& bytes, bool& png);
    // Where an image for `key` belongs. The caller writes the file itself (the encoder streams straight into it), so a
    // picture is never copied twice on its way into the cache.
    std::wstring PathFor(const ThumbnailKey& key, bool png) const;
    // Records one image the caller has just written and swept the folder back under its cap. `path` is never the file
    // that is removed: the picture a request just answered stays readable for the answer that names it.
    void Commit(const std::wstring& path, uint64_t bytes);
    // Remembers that the file `key` names gave no picture, and answers whether that is still remembered at `now_ms`.
    // Without it every redraw of a tile without a picture asked the shell and the decoder again.
    void RememberNoPicture(const ThumbnailKey& key, int64_t now_ms);
    bool HasNoPicture(const ThumbnailKey& key, int64_t now_ms) const;
    // The folder in use, empty when it could not be named.
    const std::wstring& root() const {
        return root_;
    }

private:
    struct NoPicture {
        ThumbnailKey key;
        int64_t until_ms = 0;
    };

    // One pass over the folder: removes what an earlier build named and this one never reads again, sums the rest and
    // removes the oldest until the total fits the cap.
    void Sweep(const std::wstring& keep);
    bool Touch(const std::wstring& path) const;

    std::wstring root_;
    uint64_t max_bytes_ = kThumbnailCacheBytes;
    std::function<void(int32_t, const std::string&)> log_;
    // What the folder is believed to hold. It is corrected by every sweep and is the only reason a store is not also a
    // folder walk: a store that does not push this over the cap costs one write and no enumeration.
    uint64_t estimate_bytes_ = 0;
    bool prepared_ = false;
    std::deque<NoPicture> no_picture_;  // oldest first
    // The last sweep met more entries than it examines, so the next store sweeps again instead of trusting the
    // estimate.
    bool truncated_ = false;
};

}  // namespace ce::frontend::agent
