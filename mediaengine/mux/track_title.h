#pragma once

extern "C" {
#include <libavformat/avformat.h>
}

#include <string>
#include <string_view>

// Writes a track's title where players and editors look for it.

namespace ce::mux {

inline void SetTrackTitle(const AVFormatContext* format, AVStream* stream, const std::string& title) {
    if (!stream || title.empty())
        return;
    av_dict_set(&stream->metadata, "title", title.c_str(), 0);
    // MP4 and MOV carry a title where few programs look for it; what they show, and all FFmpeg reads back, is the name of
    // the track's handler.
    const std::string_view muxer = format && format->oformat ? format->oformat->name : "";
    if (muxer == "mp4" || muxer == "mov" || muxer == "ipod")
        av_dict_set(&stream->metadata, "handler_name", title.c_str(), 0);
}

}  // namespace ce::mux
