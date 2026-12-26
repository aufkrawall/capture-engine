// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "staging_reader.h"

extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/mem.h>
}

#include <algorithm>
#include <cstring>
#include <utility>

namespace ce::media {
namespace {

constexpr int kReadBufferBytes = 256 * 1024;

std::string Utf8Path(const std::filesystem::path& path) {
    const std::u8string text = path.u8string();
    return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

}  // namespace

StagingReader::StagingReader(const volatile long* cancel, StagingReadFn read) : cancel_(cancel), read_(std::move(read)) {
    if (!read_) {
        read_ = [](HANDLE file, void* buffer, DWORD size, DWORD* got) {
            return ReadFile(file, buffer, size, got, nullptr) != FALSE;
        };
    }
}

StagingReader::~StagingReader() {
    Close();
}

void StagingReader::Close() {
    if (format_)
        avformat_close_input(&format_);
    if (io_) {
        av_freep(static_cast<void*>(&io_->buffer));
        avio_context_free(&io_);
    }
    if (file_ != INVALID_HANDLE_VALUE) {
        CloseHandle(file_);
        file_ = INVALID_HANDLE_VALUE;
    }
}

StagingReader::OpenResult StagingReader::Open(const std::filesystem::path& staging) {
    Close();
    size_ = 0;
    position_ = 0;
    readFailed_ = false;
    readError_ = 0;
    readErrorAt_ = 0;
    mediaEnd_ = 0;
    end_ = End::kNotReached;

    file_ = CreateFileW(staging.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    LARGE_INTEGER size{};
    if (file_ == INVALID_HANDLE_VALUE || !GetFileSizeEx(file_, &size) || size.QuadPart < 0) {
        readFailed_ = true;
        readError_ = GetLastError();
        return OpenResult::kReadFailed;
    }
    size_ = static_cast<uint64_t>(size.QuadPart);

    auto* buffer = static_cast<unsigned char*>(av_malloc(kReadBufferBytes));
    if (buffer) {
        io_ = avio_alloc_context(buffer, kReadBufferBytes, 0, this, &StagingReader::ReadThunk, nullptr,
                                 &StagingReader::SeekThunk);
        if (!io_)
            av_free(buffer);
    }
    AVFormatContext* format = io_ ? avformat_alloc_context() : nullptr;
    if (!format) {
        readFailed_ = true;
        readError_ = ERROR_NOT_ENOUGH_MEMORY;
        return OpenResult::kReadFailed;
    }
    format->pb = io_;
    format->interrupt_callback.callback = &StagingReader::InterruptThunk;
    format->interrupt_callback.opaque = this;
    // The name only helps FFmpeg to recognise the container; the bytes come through `io_`.
    if (avformat_open_input(&format, Utf8Path(staging).c_str(), nullptr, nullptr) < 0)  // frees `format` on failure
        return FailedOpen();
    format_ = format;
    if (avformat_find_stream_info(format_, nullptr) < 0 || readFailed_ || Canceled())
        return FailedOpen();
    return OpenResult::kOpened;
}

StagingReader::OpenResult StagingReader::FailedOpen() const {
    if (Canceled())
        return OpenResult::kCanceled;
    return readFailed_ ? OpenResult::kReadFailed : OpenResult::kUnreadable;
}

bool StagingReader::Next(AVPacket* packet) {
    if (!format_ || end_ != End::kNotReached)
        return false;
    const int result = av_read_frame(format_, packet);
    if (result >= 0 && !Canceled()) {
        if (packet->pos >= 0)
            mediaEnd_ = std::max(mediaEnd_, static_cast<uint64_t>(packet->pos) + static_cast<uint64_t>(packet->size));
        return true;
    }
    if (result >= 0)
        av_packet_unref(packet);
    // A recording that was cut off ends inside a cluster or a fragment. Its demuxer ran into the end of the file, which
    // is what counts here: the MP4 demuxer also answers "end of file" to a fragment it cannot parse in the middle.
    const bool complete = !readFailed_ && !Canceled() &&
                          (avio_feof(io_) || static_cast<uint64_t>(std::max<int64_t>(avio_tell(io_), 0)) >= size_ ||
                           OnlyAnIndexFollows(mediaEnd_));
    if (Canceled())
        end_ = End::kCanceled;
    else if (readFailed_)
        end_ = End::kReadFailed;
    else
        end_ = complete ? End::kEndOfData : End::kDamaged;
    return false;
}

// Whether everything from `offset` on is what an MP4 has behind its media. FFmpeg read that when it opened the file.
bool StagingReader::OnlyAnIndexFollows(uint64_t offset) {
    while (offset < size_) {
        uint8_t header[16] = {};
        if (size_ - offset < 8)
            return true;  // cut off in front of the next box
        if (Seek(static_cast<int64_t>(offset), SEEK_SET) < 0)
            return false;
        int have = 0;
        const int want = static_cast<int>(std::min<uint64_t>(sizeof(header), size_ - offset));
        while (have < want) {
            const int got = Read(header + have, want - have);
            if (got <= 0)
                return false;
            have += got;
        }
        const char* const type = reinterpret_cast<const char*>(header) + 4;
        const bool index = std::memcmp(type, "moov", 4) == 0 || std::memcmp(type, "mfra", 4) == 0 ||
                           std::memcmp(type, "free", 4) == 0;
        const uint64_t boxSize = AV_RB32(header) == 1 && have == 16 ? AV_RB64(header + 8) : AV_RB32(header);
        if (!index || boxSize < 8)
            return false;
        if (boxSize >= size_ - offset)
            return true;
        offset += boxSize;
    }
    return true;
}

std::string StagingReader::FailureDetail() const {
    if (!readFailed_)
        return {};
    return "read error " + std::to_string(readError_) + " at " + std::to_string(readErrorAt_) + " of " +
           std::to_string(size_);
}

int StagingReader::ReadThunk(void* opaque, uint8_t* buffer, int size) {
    return static_cast<StagingReader*>(opaque)->Read(buffer, size);
}

int64_t StagingReader::SeekThunk(void* opaque, int64_t offset, int whence) {
    return static_cast<StagingReader*>(opaque)->Seek(offset, whence);
}

int StagingReader::InterruptThunk(void* opaque) {
    return static_cast<const StagingReader*>(opaque)->Canceled() ? 1 : 0;
}

int StagingReader::Read(uint8_t* buffer, int size) {
    if (size <= 0)
        return 0;
    if (Canceled())
        return AVERROR_EXIT;
    if (position_ >= size_)
        return AVERROR_EOF;
    DWORD got = 0;
    const bool ok = read_(file_, buffer, static_cast<DWORD>(size), &got);
    // Nothing read in front of the end is a failure too: a share that drops out can answer with an empty read.
    if (!ok || got == 0) {
        if (!readFailed_) {
            readFailed_ = true;
            readError_ = ok ? static_cast<DWORD>(ERROR_HANDLE_EOF) : GetLastError();
            readErrorAt_ = position_;
        }
        return AVERROR(EIO);
    }
    position_ += got;
    return static_cast<int>(got);
}

int64_t StagingReader::Seek(int64_t offset, int whence) {
    const int mode = whence & ~AVSEEK_FORCE;
    if (mode == AVSEEK_SIZE)
        return static_cast<int64_t>(size_);
    int64_t target = -1;
    if (mode == SEEK_SET)
        target = offset;
    else if (mode == SEEK_CUR)
        target = static_cast<int64_t>(position_) + offset;
    else if (mode == SEEK_END)
        target = static_cast<int64_t>(size_) + offset;
    if (target < 0)
        return AVERROR(EINVAL);
    LARGE_INTEGER distance{};
    distance.QuadPart = target;
    if (!SetFilePointerEx(file_, distance, nullptr, FILE_BEGIN)) {
        if (!readFailed_) {
            readFailed_ = true;
            readError_ = GetLastError();
            readErrorAt_ = static_cast<uint64_t>(target);
        }
        return AVERROR(EIO);
    }
    position_ = static_cast<uint64_t>(target);
    return target;
}

}  // namespace ce::media
