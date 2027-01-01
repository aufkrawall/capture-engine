// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// Reads an interrupted recording for its repair. FFmpeg ends a file whose storage fails like a file that is simply over:
// av_read_frame() returns an error either way, and several demuxers turn a failed read into "end of file". A repair that
// cannot tell them apart takes the first five minutes of an hour for the whole recording and then deletes the original.
// So this reader does the file access itself and knows why the packets ended.

#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

struct AVFormatContext;
struct AVIOContext;
struct AVPacket;

namespace ce::media {

// Reads at the file's position, like ReadFile (false: GetLastError() says why). Empty: ReadFile.
using StagingReadFn = std::function<bool(HANDLE file, void* buffer, DWORD size, DWORD* read)>;

class StagingReader {
public:
    enum class OpenResult {
        kOpened,
        kUnreadable,  // the bytes are there, but they are no recording FFmpeg can open
        kReadFailed,  // the storage failed; the file may be perfectly fine
        kCanceled,
    };
    enum class End {
        kNotReached,
        kEndOfData,   // everything the file holds was read
        kDamaged,     // more data follows, but it cannot be read as a recording
        kReadFailed,  // the storage failed
        kCanceled,
    };

    explicit StagingReader(const volatile long* cancel = nullptr, StagingReadFn read = {});
    ~StagingReader();
    StagingReader(const StagingReader&) = delete;
    StagingReader& operator=(const StagingReader&) = delete;

    OpenResult Open(const std::filesystem::path& staging);
    void Close();

    AVFormatContext* Format() const { return format_; }

    // The next packet, or false when there is none; ReachedEnd() then says why.
    bool Next(AVPacket* packet);
    End ReachedEnd() const { return end_; }

    uint64_t SizeBytes() const { return size_; }
    uint64_t PositionBytes() const { return position_; }

    // What went wrong with the storage, for the log: "read error 64 at 1048576 of 9000000".
    std::string FailureDetail() const;

private:
    static int ReadThunk(void* opaque, uint8_t* buffer, int size);
    static int64_t SeekThunk(void* opaque, int64_t offset, int whence);
    static int InterruptThunk(void* opaque);
    int Read(uint8_t* buffer, int size);
    int64_t Seek(int64_t offset, int whence);
    bool Canceled() const { return cancel_ && *cancel_ != 0; }
    OpenResult FailedOpen() const;
    bool OnlyAnIndexFollows(uint64_t offset);

    const volatile long* cancel_ = nullptr;
    StagingReadFn read_;
    HANDLE file_ = INVALID_HANDLE_VALUE;
    AVIOContext* io_ = nullptr;
    AVFormatContext* format_ = nullptr;
    uint64_t size_ = 0;
    uint64_t position_ = 0;
    bool readFailed_ = false;  // sticky: a demuxer may read on after a failure, but it has skipped something
    DWORD readError_ = 0;
    uint64_t readErrorAt_ = 0;
    uint64_t mediaEnd_ = 0;  // behind the last packet in the file, whatever the order they were read in
    End end_ = End::kNotReached;
};

}  // namespace ce::media
