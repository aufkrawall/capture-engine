// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The free space of the volume recordings are written to, for the status publication.
//
// The answer comes from a worker, never from the caller: a share whose server went away holds a disk query for the whole
// SMB timeout, and the caller is the engine thread, where that wait would stall recording, commands and shutdown. So a
// network drive is measured like any other, and a caller that asks before the first answer gets 0 ("not known").

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace ce::engine {

class OutputVolume {
public:
    // Answers the free bytes for a configured output folder, 0 when it has no answer. Runs on the worker and may block;
    // `stop` is set when the answer is not wanted any more.
    using Query = std::function<uint64_t(const std::string& configuredDirectory, const std::atomic<bool>& stop)>;

    OutputVolume();  // asks Windows
    explicit OutputVolume(Query query);
    OutputVolume(const OutputVolume&) = delete;
    OutputVolume& operator=(const OutputVolume&) = delete;
    // Breaks a query that is still waiting on a server, then joins the worker.
    ~OutputVolume();

    // The last answer for this folder, without waiting; starts the next query when that answer is due. It is due often
    // while `live` (a recording fills the volume) and rarely while idle, so an idle CaptureEngine leaves a share alone.
    uint64_t FreeBytes(const std::string& configuredDirectory, bool live, uint64_t nowMs);

private:
    void Run();

    Query query_;
    std::atomic<bool> stop_{false};
    std::mutex mutex_;  // everything below
    std::condition_variable wake_;
    std::string directory_;
    uint64_t freeBytes_ = 0;
    uint64_t askedMs_ = 0;
    bool asked_ = false;    // directory_ was asked for at least once
    bool live_ = false;     // what the last caller said
    bool pending_ = false;  // a query is wanted or running
    std::thread worker_;    // last: started on the first question
};

// The folder one level up, for a folder that does not exist yet; empty above the volume or the share. Both take and
// answer a trailing separator. Exposed for the tests.
std::wstring ParentVolumeFolder(const std::wstring& folder);

}  // namespace ce::engine
