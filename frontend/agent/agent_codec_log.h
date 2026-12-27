// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

#include <mutex>

extern "C" {
#include <libavutil/log.h>
}

namespace ce::frontend::agent {

// FFmpeg writes its diagnostics to stderr, and several demuxers and decoders name the file they could not read. This
// process logs through the tray's [WebUI.Agent] lines and none of them may carry a path, so the level is quiet while
// any of these lives and is put back by the last one: the level belongs to the process, and a thumbnail is built beside
// whatever the session's own thread does (agent_thumbnail_build.h).
class QuietCodecLog {
public:
    QuietCodecLog() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (count_++ == 0) {
            level_to_restore_ = av_log_get_level();
            av_log_set_level(AV_LOG_QUIET);
        }
    }
    ~QuietCodecLog() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (--count_ == 0)
            av_log_set_level(level_to_restore_);
    }
    QuietCodecLog(const QuietCodecLog&) = delete;
    QuietCodecLog& operator=(const QuietCodecLog&) = delete;

private:
    static inline std::mutex mutex_;
    static inline int count_ = 0;
    static inline int level_to_restore_ = 0;
};

}  // namespace ce::frontend::agent
