// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The audio half of media_segment (llm-wiki/webui-agent.md, "The media segment operation").
//
// One segment carries one picture track and one sound track. The picture is always copied - no decoder is opened and no
// frame is encoded - and this unit owns everything else: which of the file's audio streams the sound is, and how it gets
// into the fragmented MP4.
//
//   -1  the audio the file already holds: its first audio stream. A codec a browser plays, or one this build cannot
//       decode, is copied as it stands - the plain re-mux a four-field request answered before this field existed. A
//       codec this build decodes but a browser does not (ALAC, PCM) is encoded like an ordinal, because a copy of it is
//       a piece no player can sound.
//   0.. one track, by its audio-stream ordinal - the number probe_media reports for it.
//   -2  every audio track, decoded, converted to one rate and layout with libswresample and summed on the CPU.
//
// The codec rule is one function (SegmentAudioCopies) and it applies to a track a request names: a track whose codec a
// browser decodes out of MP4 and this build's muxer writes - AAC, Opus, FLAC - is copied, so it costs a re-mux and
// nothing else; every other named track (ALAC, PCM) is decoded and encoded to AAC, which is the one sound every browser
// family plays. A mix is always encoded to AAC, because a sum of tracks is not a track.
//
// The encode runs at one rate and one layout - 48 kHz, stereo unless every chosen track is mono - so a 96 kHz source, a
// 5.1 source and a mono microphone all arrive as something a browser plays, and the mix has one format to sum in. The
// timeline is the source's own: the encoded frames carry the times the decoded ones arrived with, so a player that
// seeks by time finds the sound where the picture is.
//
// A mix is summed in a bounded window: its front is emitted as soon as every track that can still contribute has
// reached it, so a recording whose tracks start within milliseconds - which is every capture this runtime writes - keeps
// a window of a few frames. A track that has not started yet is waited for while the window has room, because emitting
// past its first sound would cut that sound off; a track that contributes nothing to the piece at all - one whose
// packets all lie outside the slice - never starts, and once the window can no longer take the wait its silence stops
// holding the front back rather than turning the piece into a refusal. A track whose first sound is more than a window
// behind the samples already written is its own refusal (SegmentAudioOutcome::Mix): a silently truncated mix would be a
// different recording from the one that was asked for.
//
// The sum carries no headroom by design: the mix clips at full scale where two tracks together exceed it, rather than
// being scaled down (which would quieten every track that does not) or wrapped. And the sound of one piece is the range
// it was asked for: the last converted samples, including what the resamplers and the encoder still hold when the input
// ends, are written up to the range's end and no further.
//
// FFmpeg's headers carry no `extern "C"` guard of their own in this build (the mediaengine units wrap them the same
// way), so the includes below are inside one, exactly as agent_media_segment.cpp does.

#include "frontend/agent/agent_media_segment.h"

#include <cstdint>
#include <vector>

// A build without FFmpeg compiles this unit and answers nothing with it: CE_WEBUI_MEDIA_SEGMENT is 0 there, exactly as it
// is for the body that owns this one.
#if CE_WEBUI_MEDIA_SEGMENT

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswresample/swresample.h>
}

namespace ce::frontend::agent {

// The rate the sound is encoded at, and the widest window a mix may be summed in. The window is two orders of magnitude
// wider than the gap between the tracks of one capture.
constexpr int kSegmentAudioSampleRate = 48000;
constexpr int64_t kMaxMixWindowMs = 10000;
// How far an encoded piece's sound runs past its slice's end. The next piece's picture begins at its keyframe, at or
// before this slice's end, and its sound at the first frame after that; this overlap is what keeps this piece's own
// sound reaching past its last picture, and the player's SourceBuffer replaces the overlap frame for frame because both
// pieces encode on the same 1024-sample grid. A copied track overlaps the same way.
constexpr int64_t kSegmentAudioOverlapMs = 100;
// How much sound before a piece's first picture the segmenter decodes. None of it reaches the player: it is what the
// encoder primes on and what a decoder that starts mid-stream needs before its output is right (Opus asks for 80 ms,
// AAC for a frame), so the first packet a piece keeps is already the encoder's real sound.
constexpr int64_t kSegmentAudioPrerollMs = 200;

// True when a stream with this codec is copied into the segment rather than encoded: the three codecs a browser decodes
// out of fragmented MP4 and this build's mp4 muxer writes. Exposed as one function because it is the whole policy, and
// the rows that pin it drive every codec id this build can meet rather than one fixture's.
bool SegmentAudioCopies(AVCodecID codec);

// Why a selection could not become a sound track. Each one gets a sentence of its own in agent_media_segment.cpp,
// because the person's next move differs: pick another track, open a file that has audio, or accept that this file
// cannot be played with a mix.
enum class SegmentAudioOutcome {
    Ok,
    NoAudio,     // a track or a mix was named, and the file holds no audio stream at all
    OutOfRange,  // a track ordinal past the last audio stream the file holds
    Encoder,     // the decoder or the encoder this selection needs could not be opened, or refused a frame
    Mix          // two tracks are more than kMaxMixWindowMs apart, so one segment cannot sum them
};

// The FFmpeg code behind a failure, 0 for the outcomes that are not a library answer, and how many audio tracks the file
// holds when the selection was an ordinal past the last of them - the one number a person needs to correct it. Passed by
// reference through every call so the sentence a person reads never carries a number and the log line does.
struct SegmentAudioFailure {
    SegmentAudioOutcome outcome = SegmentAudioOutcome::Ok;
    int64_t code = 0;
    int64_t available = 0;
};

// One segment's sound: the stream it writes, the decoder of every track that is not copied, and the encoder that ends up
// being the one audio stream of the segment. The video side stays in the segmenter, because it is a copy.
class SegmentAudio {
public:
    SegmentAudio();
    ~SegmentAudio();
    SegmentAudio(const SegmentAudio&) = delete;
    SegmentAudio& operator=(const SegmentAudio&) = delete;

    // Resolves `selection` against `input`'s audio streams and adds the segment's one audio stream to `output`, which
    // must be a fresh context whose header has not been written yet. `end_ms` is the slice's end on the source's own
    // timeline, which is the timeline the output packets carry: the sound this piece produces stops there, 0 for no
    // bound. `input` is only read, and both must outlive this object. A file with no audio and a selection of -1 adds no
    // stream: a segment of a silent recording is a picture, exactly as it is today.
    SegmentAudioOutcome Configure(AVFormatContext& input, AVFormatContext& output, int64_t selection, int64_t end_ms,
                                  SegmentAudioFailure& failure);

    // True when `stream_index` is one of the input streams this object reads: the copied stream, or a decoded track.
    // Every other stream is the segmenter's business.
    bool Wants(int stream_index) const;

    // Where the piece's picture begins (its first keyframe, or the slice's start for a file without one), on `time_base`.
    // Called before the first Feed; the sound, copied or encoded, begins with the first frame at or after this time.
    // Never before it: a SourceBuffer starts a piece at its earliest packet of any track and removes every picture it
    // holds from there to the piece's first one, so sound that leads by 200 ms takes 24 pictures of a 120 fps recording
    // off the previous piece's end - a visible jump at every boundary. The frame or less of sound missing at a piece a
    // seek lands on is inside the gap every browser plays across. Without it the encoder keeps from its second frame on.
    void SetStart(int64_t stamp, AVRational time_base);

    // One packet of a stream Wants() accepted: copied into the segment, or decoded (and summed) and encoded.
    bool Feed(const AVPacket& packet, SegmentAudioFailure& failure);

    // The end of the slice: closes every decoder, sums what the mix still holds, and flushes the encoder's own delay
    // into `output`. Every segment that produced packets calls it once.
    bool Drain(SegmentAudioFailure& failure);

    // The output stream this unit wrote, or -1 when the segment carries no sound at all.
    int output_index() const { return output_index_; }

private:
    // One decoded input track: the decoder, the converter to the segment's own sample format, and where its samples sit
    // on the output timeline.
    struct Track {
        AVCodecContext* decoder = nullptr;
        SwrContext* resampler = nullptr;
        AVFrame* frame = nullptr;
        std::vector<float> planar;  // one converted frame, planar float at the segment's rate and layout
        int stream_index = -1;
        int in_channels = 0;   // the channels the converter was opened with, which is what one frame carries
        int64_t position = 0;  // the output sample the next converted frame begins at
        int64_t covered = 0;   // the mix window: how far this track has contributed
        // How far a frame's own timestamp may stray from where the previous frame ended before the track is moved
        // there: two ticks of the stream's time base (a millisecond base rounds by 48 samples), at least a millisecond.
        int64_t tolerance = 0;
        bool started = false;
        bool ended = false;
        bool placed = false;  // a run of this track has reached the mix or the encoder
    };

    // The one encoder a segment that is not a copy carries, with the frame it fills before sending.
    struct Encoder {
        AVCodecContext* context = nullptr;
        AVFrame* frame = nullptr;
        int frame_size = 0;    // the samples one frame of this encoder carries
        int64_t position = 0;  // the output sample frame->data[0] holds
        int filled = 0;
        bool started = false;  // anchored on the frame grid by the first run
    };

    // A run of planar float samples at one position of the output timeline.
    struct SampleRun {
        const float* channels[8] = {};
        int channel_count = 0;
        int samples = 0;
        int64_t position = 0;
    };

    // Adds the segment's one audio stream to `*output_`: a copy of `stream`, or the AAC encoder's own stream.
    bool AddCopyStream(const AVStream& stream, SegmentAudioFailure& failure);
    bool AddEncoderStream(SegmentAudioFailure& failure);
    // Opens the converter and the decoder of one input stream.
    bool OpenTrack(const AVStream& stream, int stream_index, SegmentAudioFailure& failure);
    // Feeds one decoded frame: converts it, then hands it to the mix window or to the encoder.
    bool OnFrame(Track& track, AVFrame* frame, SegmentAudioFailure& failure);
    bool ReadFrames(Track& track, SegmentAudioFailure& failure);
    // Hands `produced` converted samples out of `track.planar` to the mix window or the encoder, at the track's own place
    // on the output timeline - as far as the range's end, which is the last sample this piece may write.
    bool PlaceRun(Track& track, int produced, int capacity, SegmentAudioFailure& failure);
    // The converter's own delay at the end of the input: the samples still inside it are this range's last ones, and a
    // track that only ever decoded its packets would lose them.
    bool FlushTrack(Track& track, SegmentAudioFailure& failure);
    // Opens the mix window at `start`, holding no samples yet.
    void OpenWindow(int64_t start);
    // The mix window: adds one converted run at its own position, then emits what every track has covered. `first` is a
    // track's first run, which may move the window back while nothing is written and is a refusal behind the front.
    bool MixIn(const SampleRun& run, bool first, SegmentAudioFailure& failure);
    // Writes what the front reaches, which is the least advanced sample of every track that can still contribute to the
    // window. `required` is how many samples the caller must fit into the window; a track that has not started yet is
    // waited for only while that wait is free.
    bool EmitMix(int64_t required, SegmentAudioFailure& failure);
    // The encoder's frame buffer: copies a run in at its position, padding a gap with silence and dropping an overlap.
    bool Write(const SampleRun& run, SegmentAudioFailure& failure);
    // Fills the buffer with silence up to `position`, sending every full frame on the way.
    bool PadTo(int64_t position, SegmentAudioFailure& failure);
    // The encoder keeps a reference to a frame it was sent, so the buffer is made writable before a new frame is filled.
    bool EnsureWritable(SegmentAudioFailure& failure);
    // Sends the buffer's frame, then writes the packets the encoder answers with.
    bool SendFrame(SegmentAudioFailure& failure);
    // Writes every packet the encoder is ready to answer with, as far as it has any.
    bool ReadEncoderPackets(SegmentAudioFailure& failure);
    // Closes the encoder and writes what its own delay still held.
    bool FlushEncoder(SegmentAudioFailure& failure);
    void Close();

    AVFormatContext* input_ = nullptr;
    AVFormatContext* output_ = nullptr;
    int output_index_ = -1;
    int copied_stream_ = -1;  // the input stream of a copied track, -1 for an encoded one
    int channels_ = 0;
    // The output sample the slice ends at plus kSegmentAudioOverlapMs, 0 for no bound: the sound this piece writes stops
    // here.
    int64_t end_position_ = 0;
    // The output sample the piece's picture begins at (SetStart), INT64_MIN when it was never named.
    int64_t start_position_ = INT64_MIN;
    // The first encoded packet this piece writes: the first grid frame at or after start_position_, so neither the
    // encoder's priming nor its pre-roll ever reaches the player.
    int64_t keep_from_ = INT64_MIN;
    // The mix has written its first block: until then the window may still move back to a track that starts earlier.
    bool mix_emitted_ = false;
    std::vector<Track> tracks_;
    Encoder encoder_;
    // The mix window, planar float: `channels_` runs of window_capacity_ samples, holding the output samples between
    // window_start_ and window_end_.
    std::vector<float> window_;
    int64_t window_capacity_ = 0;
    int64_t window_start_ = 0;
    int64_t window_end_ = 0;
    bool window_open_ = false;
    bool mixing_ = false;
};

}  // namespace ce::frontend::agent

#endif  // CE_WEBUI_MEDIA_SEGMENT
