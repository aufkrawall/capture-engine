// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/agent/agent_thumbnail_build.h"

#include <windows.h>

#include <objbase.h>

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace ce::frontend::agent {
namespace {

// The shell's handlers are COM servers and the encoder creates a WIC factory: both need an apartment on their thread.
class ComApartment {
public:
    ComApartment() : result_(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE)) {}
    ~ComApartment() {
        if (SUCCEEDED(result_))
            CoUninitialize();
    }
    ComApartment(const ComApartment&) = delete;
    ComApartment& operator=(const ComApartment&) = delete;

private:
    HRESULT result_;
};

// A build that failed after the encoder wrote the file would leave it in the cache folder otherwise: the cache
// accounts only what it commits, so an orphaned picture would grow the folder past its cap until some later sweep
// happened to run. Best effort, like every deletion in the cache - a file another program holds open stays, and the
// failure the page is told about is the encode's own.
void RemoveAbandonedOutput(const std::wstring& path) {
    if (!path.empty())
        DeleteFileW(path.c_str());
}

}  // namespace

ThumbnailBuilder::ThumbnailBuilder(ThumbnailProducer shell, ThumbnailProducer decode, ThumbnailEncoder encode)
    : shell_(std::move(shell)), decode_(std::move(decode)), encode_(std::move(encode)) {}

ThumbnailBuilder::~ThumbnailBuilder() {
    // No request can be in here any more, so the slots are this thread's alone; the builds still take the lock to
    // report, which is why it is not held across the joins.
    for (const std::unique_ptr<Slot>& slot : slots_)
        slot->thread.join();
}

bool ThumbnailBuilder::Building(const ThumbnailKey& key) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return FindLocked(key) != nullptr;
}

std::optional<ThumbnailBuild> ThumbnailBuilder::Build(const ThumbnailJob& job, std::chrono::milliseconds wait) {
    const auto deadline = std::chrono::steady_clock::now() + wait;
    std::unique_lock<std::mutex> lock(mutex_);
    Slot* slot = FindLocked(job.key);
    if (slot == nullptr) {
        if (!finished_.wait_until(lock, deadline, [this] {
                return slots_.size() < kMaxThumbnailBuilds ||
                       std::any_of(slots_.begin(), slots_.end(),
                                   [](const std::unique_ptr<Slot>& candidate) { return candidate->build.has_value(); });
            }))
            return std::nullopt;
        // Every slot was taken and one of them just finished: its picture waits for TakeFinished(), which the next
        // request calls first, so this one is asked again rather than started over the bound.
        if (slots_.size() >= kMaxThumbnailBuilds)
            return std::nullopt;
        slots_.push_back(std::make_unique<Slot>());
        slot = slots_.back().get();
        slot->key = job.key;
        slot->thread = std::thread([this, slot](const ThumbnailJob& work) {
            ThumbnailBuild build = Produce(work);
            std::lock_guard<std::mutex> done(mutex_);
            slot->build = std::move(build);
            finished_.notify_all();
        }, job);
    }
    if (!finished_.wait_until(lock, deadline, [slot] { return slot->build.has_value(); }))
        return std::nullopt;
    return CollectLocked(slot);
}

std::vector<ThumbnailBuild> ThumbnailBuilder::TakeFinished() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<ThumbnailBuild> builds;
    for (size_t index = slots_.size(); index-- > 0;) {
        if (slots_[index]->build.has_value())
            builds.push_back(CollectLocked(slots_[index].get()));
    }
    return builds;
}

ThumbnailBuilder::Slot* ThumbnailBuilder::FindLocked(const ThumbnailKey& key) const {
    const auto found = std::find_if(slots_.begin(), slots_.end(),
                                    [&key](const std::unique_ptr<Slot>& slot) { return slot->key == key; });
    return found == slots_.end() ? nullptr : found->get();
}

ThumbnailBuild ThumbnailBuilder::CollectLocked(const Slot* slot) {
    const auto found = std::find_if(slots_.begin(), slots_.end(),
                                    [slot](const std::unique_ptr<Slot>& candidate) { return candidate.get() == slot; });
    if (found == slots_.end())
        throw std::logic_error("Cannot collect an unknown thumbnail");
    auto& ready = (*found)->build;
    if (!ready)
        throw std::logic_error("Cannot collect an unfinished thumbnail");
    ThumbnailBuild build = std::move(*ready);
    // The build was reported under the lock this call holds, so the thread has nothing left to wait for.
    (*found)->thread.join();
    slots_.erase(found);
    return build;
}

ThumbnailBuild ThumbnailBuilder::Produce(const ThumbnailJob& job) const {
    const ComApartment apartment;
    ThumbnailBuild build;
    build.key = job.key;
    ThumbnailImage image;
    std::string shell_why;
    // A producer this build was not given is one that answered nothing: the other one is asked instead of calling an
    // empty std::function.
    build.from_shell = shell_ && shell_(job.file, job.key.box_width, job.key.box_height, image, shell_why);
    if (!build.from_shell) {
        std::string decode_why;
        if (!decode_ || !decode_(job.file, job.key.box_width, job.key.box_height, image, decode_why)) {
            build.why = "no picture - shell said \"" + shell_why + "\", decode said \"" + decode_why + "\"";
            return build;
        }
    }
    if (!image.valid()) {
        build.why = "a producer answered a picture with no pixels (" + std::to_string(image.width) + "x" +
                    std::to_string(image.height) + ")";
        return build;
    }
    std::string why;
    // Whatever a producer answered, what is stored fits the box.
    if (!FitImageIntoBox(image, job.key.box_width, job.key.box_height, why)) {
        build.result = ThumbnailBuildResult::ScaleFailed;
        build.why = "scaling failed: " + why;
        return build;
    }
    // Only a picture that lets the background through needs PNG - an icon-backed provider, a picture with holes in it.
    // Everything else is a tenth of the bytes as JPEG. A decoded frame is opaque by construction.
    build.png = build.from_shell && ResolveTransparency(image);
    build.path = build.png ? job.png_path : job.jpeg_path;
    build.width = image.width;
    build.height = image.height;
    if (!encode_ || !encode_(image, build.png, build.path, build.bytes, why)) {
        // The encoder may have written part of the file before it failed.
        RemoveAbandonedOutput(build.path);
        build.result = ThumbnailBuildResult::EncodeFailed;
        build.why = "encode failed: " + why;
        return build;
    }
    if (build.bytes == 0 || build.bytes > kMaxThumbnailImageBytes) {
        // Past the bound is a file the route would not serve either; it goes before the return, not into a folder
        // the cap does not see.
        RemoveAbandonedOutput(build.path);
        build.result = ThumbnailBuildResult::EncodeFailed;
        build.why = "the encoder wrote " + std::to_string(build.bytes) + " bytes";
        return build;
    }
    build.result = ThumbnailBuildResult::Written;
    return build;
}

}  // namespace ce::frontend::agent
