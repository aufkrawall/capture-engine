// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// Building one thumbnail, away from the agent's session thread (agent_thumbnail.h owns the request and the cache).
//
// The agent answers one request at a time, and how long a picture takes is not up to it: the shell runs whatever
// thumbnail handler is installed, and a drive may have to spin up. A build therefore runs on a thread of its own, and a
// request waits for it only as long as it says. Whatever is not ready by then goes on, and is collected by the next
// request for the same picture or by TakeFinished(). Before this, one slow file cost the tray the whole agent: the call
// timed out, the agent was ended, and every page action that needs it was refused until it was running again.
//
// Only the producers run on the build's thread. The cache, the log and the page's sentences stay with the caller.

#include <cstdint>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "frontend/agent/agent_thumbnail_cache.h"
#include "frontend/agent/agent_thumbnail_image.h"

namespace ce::frontend::agent {

// Where an image is written: the caller writes it (the encoder streams straight into the file), so the body never holds
// a second copy of the bytes and a failure to write is one answer rather than a buffer that silently stayed empty.
using ThumbnailEncoder = std::function<bool(const ThumbnailImage& image, bool png, const std::wstring& path,
                                            uint64_t& bytes, std::string& why)>;
// One picture for one file and one box, or false with a `why` fragment for the log. Called on a build's own thread,
// inside a single-threaded COM apartment.
using ThumbnailProducer = std::function<bool(const std::wstring& path, uint32_t box_width, uint32_t box_height,
                                             ThumbnailImage& out, std::string& why)>;

// What to build. The key carries the box; the two paths are where the cache wants either encoding.
struct ThumbnailJob {
    ThumbnailKey key;
    std::wstring file;
    std::wstring png_path;
    std::wstring jpeg_path;
};

enum class ThumbnailBuildResult {
    Written,       // the picture stands at `path`
    NoPicture,     // neither producer answered one
    ScaleFailed,   // it could not be brought down to the box
    EncodeFailed,  // it could not be written, or not at a size this cache stores
};

struct ThumbnailBuild {
    ThumbnailKey key;
    ThumbnailBuildResult result = ThumbnailBuildResult::NoPicture;
    std::string why;  // for the log; empty when the picture was written
    bool from_shell = false;
    bool png = false;
    uint32_t width = 0;
    uint32_t height = 0;
    std::wstring path;
    uint64_t bytes = 0;
};

// Builds at the same time. The page asks for one picture after another, so more than one runs only while an earlier one
// is slow; the bound is what a folder full of slow files can occupy.
constexpr size_t kMaxThumbnailBuilds = 3;

class ThumbnailBuilder {
public:
    ThumbnailBuilder(ThumbnailProducer shell, ThumbnailProducer decode, ThumbnailEncoder encode);
    // Waits for the builds that are running: their files are half written. A handler that never returns keeps this
    // process from ending on its own, and the tray then ends it with its job (AgentHost::Stop).
    ~ThumbnailBuilder();
    ThumbnailBuilder(const ThumbnailBuilder&) = delete;
    ThumbnailBuilder& operator=(const ThumbnailBuilder&) = delete;

    bool Building(const ThumbnailKey& key) const;
    // The build for `job.key`: the one already running, or a new one. Nothing when it is not finished within `wait`, or
    // when every slot is still taken by then.
    std::optional<ThumbnailBuild> Build(const ThumbnailJob& job, std::chrono::milliseconds wait);
    // The builds that finished after their request had been answered.
    std::vector<ThumbnailBuild> TakeFinished();

private:
    struct Slot {
        ThumbnailKey key;
        std::thread thread;
        std::optional<ThumbnailBuild> build;  // guarded by mutex_, set as the thread's last act
    };

    ThumbnailBuild Produce(const ThumbnailJob& job) const;
    Slot* FindLocked(const ThumbnailKey& key) const;
    // Removes a finished slot; the join only waits for the thread's return.
    ThumbnailBuild CollectLocked(const Slot* slot);

    const ThumbnailProducer shell_;
    const ThumbnailProducer decode_;
    const ThumbnailEncoder encode_;
    mutable std::mutex mutex_;
    std::condition_variable finished_;
    std::vector<std::unique_ptr<Slot>> slots_;
};

}  // namespace ce::frontend::agent
