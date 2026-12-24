// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/agent/agent_protocol.h"

#include "frontend/agent/discovery_exe.h"

#include <utility>

namespace ce::frontend::agent {
namespace {

// The shapes below are the whole protocol's semantics. Fields are signed 64-bit values whose meaning is fixed
// here and nowhere else; strings are UTF-8 and carry a path, a name, a nonce or a sentence.
//
// Ten of these ops have bodies in this build: open_for_read, list_folder, rename, recycle, reveal, open_external and
// pick_folder in frontend/agent/agent_file_ops.cpp, launch in frontend/agent/agent_launch.cpp, and discover_games and
// find_game_executable in frontend/agent/agent_discovery_ops.cpp. The rest declare their request and reply shape so a
// handler can be added without changing a byte on the wire, and answer NotImplementedInThisBuild until then.
constexpr AgentOpSpec kOpTable[] = {
    // Hello: the agent's first frame. One string, the per-launch nonce as lower-case hex. The tray's reply carries
    // either status Ok and nothing, or a refusal and its sentence.
    {AgentOp::Hello,
     "hello",
     {0, 0, 1, 1, 1, kMaxNonceHexBytes},
     {0, 0, 0, 1, 0, kMaxSentenceBytes},
     "The desktop-user agent handshake is not implemented in this build."},
    // OpenForRead: field 0 = open flags (0 for now), string 0 = the path. Reply: field 0 = the value of the file
    // handle in the agent's own process, which the tray duplicates out of it so no byte ever crosses the pipe, field 1
    // = last write time in Unix milliseconds, string 0 = the canonical path that was opened, string 1 = its content
    // type.
    {AgentOp::OpenForRead,
     "open_for_read",
     {1, 1, 1, 1, 1, kMaxPathBytes},
     {2, 2, 1, 2, 0, kMaxPathBytes},
     "Opening a file as the desktop user is not implemented in this build."},
    // ListFolder: field 0 = page cursor, field 1 = entries per page, string 0 = the folder. Reply: field 0 = the next
    // cursor (0 = done), field 1 = the number of entries, field 2 = 1 when more pages follow, string 0 = the canonical
    // folder, then one entry per string as "name|size|D|modified" for a folder or "name|size|F|modified" for a file,
    // `modified` its last write time in Unix milliseconds (FormatListEntryRecord) - one string per entry and one
    // delimiter Windows forbids in a name is what keeps the record unambiguous.
    {AgentOp::ListFolder,
     "list_folder",
     {2, 2, 1, 1, 1, kMaxPathBytes},
     {3, 3, 1, kMaxStrings, 1, kMaxPathBytes},
     "Listing a folder as the desktop user is not implemented in this build."},
    // Rename: strings 0 and 1 = the old and the new path. Reply: string 0 = the new path.
    {AgentOp::Rename,
     "rename",
     {0, 0, 2, 2, 1, kMaxPathBytes},
     {0, 0, 1, 1, 1, kMaxPathBytes},
     "Renaming a file as the desktop user is not implemented in this build."},
    // Recycle: string 0 = the path. Reply: field 0 = the bytes the item occupied, string 0 = the path.
    {AgentOp::Recycle,
     "recycle",
     {0, 0, 1, 1, 1, kMaxPathBytes},
     {1, 1, 1, 1, 1, kMaxPathBytes},
     "Moving a file to the recycle bin as the desktop user is not implemented in this build."},
    // Reveal: string 0 = the path. Reply: string 0 = the path that Explorer selected.
    {AgentOp::Reveal,
     "reveal",
     {0, 0, 1, 1, 1, kMaxPathBytes},
     {0, 0, 1, 1, 1, kMaxPathBytes},
     "Showing a file in Explorer as the desktop user is not implemented in this build."},
    // PickFolder: field 0 = picker flags (kPickProgram = choose a program file instead of a folder), string 0 = the
    // folder to start in, empty for the dialog's own choice. Reply: string 0 = what the person chose, empty when they
    // cancelled - which is why this reply's one string may be empty.
    {AgentOp::PickFolder,
     "pick_folder",
     {1, 1, 1, 1, 0, kMaxPathBytes},
     {0, 0, 1, 1, 0, kMaxPathBytes},
     "Choosing a folder as the desktop user is not implemented in this build."},
    // Launch: field 0 = launch flags (0 = a program, the only value this build performs), string 0 = its command line:
    // the program followed by its arguments, which travel verbatim because a profile's launch line carries its own
    // switches. Reply: field 0 = the started process id, string 0 = the canonical path that was started, empty when
    // that name cannot be written as UTF-8 - the process is running by then, so the identifier is the answer and a
    // refusal would deny a launch that happened.
    {AgentOp::Launch,
     "launch",
     {1, 1, 1, 1, 1, kMaxPathBytes},
     {1, 1, 1, 1, 0, kMaxPathBytes},
     "Starting a program as the desktop user is not implemented in this build."},
    // Thumbnail: fields 0..2 = the box's width and height and the last write time the page's listing knows (0 for "not
    // known"), field 3, optional, = 1 to look again at a file remembered as having no picture, string 0 = the path. Reply: fields 0..2 = the picture's own width and height and its size on disk,
    // string 0 = the path of the picture in the agent's cache - never the recording's, so the tray reads a file this
    // agent wrote - and string 1 = its image type (`png` or `jpeg`), which is the Content-Type the route serves it with.
    {AgentOp::Thumbnail,
     "thumbnail",
     {3, 4, 1, 1, 1, kMaxPathBytes},
     {3, 3, 1, 2, 1, kMaxPathBytes},
     "Building a thumbnail as the desktop user is not implemented in this build."},
    // ProbeMedia: string 0 = the path. Reply: field 0 = duration in milliseconds, fields 1..2 = width and height,
    // fields 3..4 = 1 when the file has a video or an audio stream, field 5 = how many audio tracks the reply lists,
    // string 0 = the path, string 1 = the container, then one record per audio track as
    // "ordinal|codec|channels|sample_rate|language". The record is what lets a page offer a choice of track without a
    // second op: the ordinal is the number media_segment's field 4 takes, the codec one lower-case token (aac, opus,
    // flac, alac, pcm_s16le, ...) and the language an ISO 639 tag or "und". A file with more audio tracks than
    // kMaxAudioTracks reports its first kMaxAudioTracks: field 5 then counts what was sent, and nothing is refused.
    {AgentOp::ProbeMedia,
     "probe_media",
     {0, 0, 1, 1, 1, kMaxPathBytes},
     {6, 6, 2, static_cast<uint16_t>(2 + kMaxAudioTracks), 1, kMaxPathBytes},
     "Reading media information as the desktop user is not implemented in this build."},
    // MediaSegment: fields 0..3 = start, end, segment index and segment count, string 0 = the path. Field 4 is optional
    // and names the audio the segment carries: -1 = the audio the file already holds (the answer a four-field caller
    // gets, so nothing older breaks), 0..kMaxAudioTracks-1 = one track by its audio-stream ordinal, -2 = a mix of every
    // audio track on the CPU. A track whose codec a browser plays from MP4 (AAC, Opus, FLAC) is copied; anything else
    // (ALAC, PCM) is encoded to AAC. Video is copied either way.
    // Reply: field 0 = the segment's byte count, field 1 = 1 when the segment is sealed, strings 0 and 1 = the source
    // and the segment's own path.
    {AgentOp::MediaSegment,
     "media_segment",
     {4, 5, 1, 1, 1, kMaxPathBytes},
     {2, 2, 1, 2, 1, kMaxPathBytes},
     "Reading a media segment as the desktop user is not implemented in this build."},
    // DiscoverGames: field 0 = page cursor, field 1 = entries per page (1..kMaxGamePageEntries), field 2 = flags (bit 0
    // = walk the machine now, 0 = answer the cached scan); no strings at all, because the machine to scan is the one
    // the agent already runs on and a caller that could name a root could make the agent read any folder it liked.
    // Reply: field 0 = the next cursor (0 = done), field 1 = the entries this page carries, field 2 = 1 when more
    // follow, field 3 = the LimitReason code that ended the pass (0..5), field 4 = how many entries are listable in
    // total, field 5 = the generation of the scan this page was built from: 0 when no scan is cached - this process
    // has not scanned, or the cache was invalidated - otherwise DiscoveryCache::scans(). A caller that sees a
    // generation it did not expect starts again at cursor 0 rather than trusting the entries beside it.
    //
    // Each entry is two strings: "exe|selector|launcher|launch" and then its display name verbatim. The name is the
    // second string rather than a fifth part of the record because it is free text a store wrote and may hold the
    // record's own "|"; the four parts before it cannot, since a path, a file name, a code and a link never do.
    {AgentOp::DiscoverGames,
     "discover_games",
     {3, 3, 0, 0, 0, 0},
     {6, 6, 0, 2 * kMaxGamePageEntries, 0, kMaxGameRecordBytes},
     "Finding installed games as the desktop user is not implemented in this build."},
    // FindGameExecutable: field 0 = flags (0 for now), string 0 = the folder to rank. Reply: field 0 = the ExeRule
    // code that chose the executable, string 0 = the executable, string 1 = the selector a profile's `process=` line
    // takes, and every further string another build of the same game (ExeChoice::variants). A folder no rule can name
    // an executable in is answered with a refusal carrying the ranking's own reason.
    {AgentOp::FindGameExecutable,
     "find_game_executable",
     {1, 1, 1, 1, 1, kMaxPathBytes},
     {1, 1, 2, 2 + kMaxExeVariants, 1, kMaxPathBytes},
     "Choosing a game's executable as the desktop user is not implemented in this build."},
    // OpenExternal: string 0 = the path. Reply: string 0 = the canonical path the shell was handed. No fields in either
    // direction, because the answer to "open this" is the path that was opened and not a number the page acts on - and
    // the row is reveal's shape for the same reason: one path in, one path back.
    {AgentOp::OpenExternal,
     "open_external",
     {0, 0, 1, 1, 1, kMaxPathBytes},
     {0, 0, 1, 1, 1, kMaxPathBytes},
     "Opening a file with its shell association as the desktop user is not implemented in this build."},
    // ListWindows: no field and no string. Reply: field 0 = the programs found, one string per listed program, the
    // record agent_windows.h formats ("pid|executable|title"), at most kMaxWindowEntries of them. The record
    // bound is agent_windows.h's kMaxWindowRecordBytes, written out here because that header includes this one.
    {AgentOp::ListWindows,
     "list_windows",
     {0, 0, 0, 0, 0, 0},
     {1, 1, 0, kMaxWindowEntries, 1, kMaxPathBytes + 2 * kMaxNameBytes + 64},
     "Listing the programs on the desktop is not implemented in this build."},
};

constexpr size_t kOpTableSize = sizeof(kOpTable) / sizeof(kOpTable[0]);

// The table covers every op code the enum names, in order, with a name and a pending sentence each. The count
// catches a value appended without a row and the position check catches one slipped in without renumbering, so a
// new op cannot exist before its row does - which is what keeps "every op has an answer" true by compilation
// rather than by review. Together with kFailedReplyShape, which is the same for every op, this is why a refusal or
// a pending sentence can never be a frame this build is unable to encode.
constexpr bool OpTableCoversEveryOp() {
    if (kOpTableSize != static_cast<size_t>(AgentOp::ListWindows) + 1)
        return false;
    for (size_t index = 0; index < kOpTableSize; ++index) {
        if (static_cast<size_t>(kOpTable[index].op) != index)
            return false;
        if (kOpTable[index].name == nullptr || kOpTable[index].pending_sentence == nullptr)
            return false;
    }
    return true;
}
static_assert(OpTableCoversEveryOp(), "every AgentOp value has a table row with a name and a pending sentence");

uint16_t ReadU16(const char* bytes) {
    const auto* p = reinterpret_cast<const unsigned char*>(bytes);
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

uint32_t ReadU32(const char* bytes) {
    const auto* p = reinterpret_cast<const unsigned char*>(bytes);
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

int64_t ReadI64(const char* bytes) {
    uint64_t value = 0;
    const auto* p = reinterpret_cast<const unsigned char*>(bytes);
    for (int index = 7; index >= 0; --index)
        value = (value << 8) | p[index];
    return static_cast<int64_t>(value);
}

void WriteU16(std::string& out, uint16_t value) {
    out.push_back(static_cast<char>(value & 0xFF));
    out.push_back(static_cast<char>((value >> 8) & 0xFF));
}

void WriteU32(std::string& out, uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8)
        out.push_back(static_cast<char>((value >> shift) & 0xFF));
}

void WriteI64(std::string& out, int64_t value) {
    for (int shift = 0; shift < 64; shift += 8)
        out.push_back(static_cast<char>((static_cast<uint64_t>(value) >> shift) & 0xFF));
}

// A string that does not fit its op's bound is refused rather than truncated, and so is one that carries a NUL:
// every string here becomes a path or a sentence, and a path with an interior NUL means two different things to
// two different layers.
bool StringFits(const AgentShape& shape, size_t length) {
    return length >= shape.min_string_bytes && length <= shape.max_string_bytes;
}

bool IsUtf8(std::string_view text) {
    size_t index = 0;
    while (index < text.size()) {
        const auto lead = static_cast<unsigned char>(text[index]);
        if (lead == 0)
            return false;
        if (lead < 0x80) {
            ++index;
            continue;
        }
        int continuation = 0;
        uint32_t code = 0;
        uint32_t minimum = 0;
        if ((lead & 0xE0) == 0xC0) {
            continuation = 1;
            code = lead & 0x1Fu;
            minimum = 0x80u;
        } else if ((lead & 0xF0) == 0xE0) {
            continuation = 2;
            code = lead & 0x0Fu;
            minimum = 0x800u;
        } else if ((lead & 0xF8) == 0xF0) {
            continuation = 3;
            code = lead & 0x07u;
            minimum = 0x10000u;
        } else {
            return false;  // a continuation byte where a lead byte belongs, or an impossible lead
        }
        for (int offset = 1; offset <= continuation; ++offset) {
            if (index + static_cast<size_t>(offset) >= text.size())
                return false;
            const auto follow = static_cast<unsigned char>(text[index + static_cast<size_t>(offset)]);
            if ((follow & 0xC0) != 0x80)
                return false;
            code = (code << 6) | (follow & 0x3Fu);
        }
        if (code < minimum || code > 0x10FFFFu)
            return false;  // overlong form, or past the last code point
        if (code >= 0xD800u && code <= 0xDFFFu)
            return false;  // a surrogate is not a character
        index += static_cast<size_t>(continuation) + 1;
    }
    return true;
}

// The sentence a refusal carries when its caller passed nothing, or passed bytes that are not UTF-8: a failed reply
// is a frame this build must always be able to encode, since ending the session is what the sentence exists to avoid.
constexpr char kPlainRefusalSentence[] = "This action could not be completed.";

// Cuts a sentence to the frame's bound without splitting a character. A cut inside a multi-byte sequence would be
// invalid UTF-8, the frame would then fail its own shape check, and the refusal would never leave this process -
// which is the one thing a refusal must not do, since the other end is waiting for it.
std::string_view TruncateSentence(std::string_view text) {
    if (text.size() <= kMaxSentenceBytes)
        return text;
    size_t length = kMaxSentenceBytes;
    while (length > 0 && (static_cast<unsigned char>(text[length]) & 0xC0) == 0x80)
        --length;
    return text.substr(0, length);
}

// True when `text` is one token of an audio-track record: letters, digits, '_', '-' and '.', at least one byte and at
// most `max_bytes`. One alphabet for the codec and the language, because a record is split on '|' and every other byte a
// demuxer may put in a tag would make the record ambiguous; the probe writes through it and the page's route reads
// through it, so a record one end produces is a record the other end accepts.
bool TrackTokenFits(std::string_view text, size_t max_bytes) {
    if (text.empty() || text.size() > max_bytes)
        return false;
    for (const char character : text) {
        const auto byte = static_cast<unsigned char>(character);
        const bool plain = (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
                           (byte >= '0' && byte <= '9') || character == '_' || character == '-' || character == '.';
        if (!plain)
            return false;
    }
    return true;
}

// The token as the record carries it: the text itself when it is one, else `fallback`. A name this build cannot spell -
// an over-long codec name, a language tag with a space in it - becomes the record's own word for "unstated" rather than
// a record the reader refuses.
std::string TrackToken(std::string_view text, std::string_view fallback, size_t max_bytes) {
    return TrackTokenFits(text, max_bytes) ? std::string(text) : std::string(fallback);
}

// The title as the record carries it: one line of valid UTF-8, at most kMaxAudioTrackTitleBytes of it.
std::string TrackTitle(std::string_view text) {
    if (!IsUtf8(text))
        return {};
    size_t length = (std::min)(text.size(), kMaxAudioTrackTitleBytes);
    while (length < text.size() && length > 0 && (static_cast<unsigned char>(text[length]) & 0xC0) == 0x80)
        --length;  // not inside a character
    std::string title(text.substr(0, length));
    for (char& character : title) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte < 0x20 || byte == 0x7f)
            character = ' ';
    }
    return title;
}

// A numeric part as the record carries it: the number when it is inside [0, bound], else 0, which is the record's own
// "the file did not say" - the answer a container that leaves its layout to the decoder gives.
int64_t TrackNumber(int64_t value, int64_t bound) { return value >= 0 && value <= bound ? value : 0; }

// The reader's half of TrackNumber: digits only, at most nine of them, and the value inside [0, bound].
bool TrackDecimal(std::string_view text, int64_t bound, int64_t& out) {
    if (text.empty() || text.size() > 9)
        return false;
    int64_t value = 0;
    for (const char character : text) {
        if (character < '0' || character > '9')
            return false;
        value = value * 10 + static_cast<int64_t>(character - '0');
    }
    if (value > bound)
        return false;
    out = value;
    return true;
}

}  // namespace

const char* AgentStatusName(AgentStatus status) {
    switch (status) {
        case AgentStatus::Ok:
            return "ok";
        case AgentStatus::NotImplementedInThisBuild:
            return "not_implemented_in_this_build";
        case AgentStatus::Refused:
            return "refused";
        case AgentStatus::Unavailable:
            return "unavailable";
        case AgentStatus::Internal:
            return "internal";
    }
    return "unknown";
}

const char* AgentCodecErrorName(AgentCodecError error) {
    switch (error) {
        case AgentCodecError::None:
            return "none";
        case AgentCodecError::FrameTooLarge:
            return "frame_too_large";
        case AgentCodecError::Truncated:
            return "truncated";
        case AgentCodecError::UnknownOp:
            return "unknown_op";
        case AgentCodecError::RequestStatus:
            return "request_status";
        case AgentCodecError::FieldCount:
            return "field_count";
        case AgentCodecError::StringCount:
            return "string_count";
        case AgentCodecError::StringTooLong:
            return "string_too_long";
        case AgentCodecError::StringTooShort:
            return "string_too_short";
        case AgentCodecError::BadUtf8:
            return "bad_utf8";
        case AgentCodecError::TrailingBytes:
            return "trailing_bytes";
    }
    return "unknown";
}

const char* AgentExitCodeName(int code) {
    switch (static_cast<AgentExitCode>(code)) {
        case AgentExitCode::Ok:
            return "ok";
        case AgentExitCode::ArgumentError:
            return "argument error";
        case AgentExitCode::PipeUnavailable:
            return "pipe unavailable";
        case AgentExitCode::HandshakeRefused:
            return "handshake refused";
        case AgentExitCode::ProtocolError:
            return "protocol error";
        case AgentExitCode::ParentExited:
            return "parent exited";
        case AgentExitCode::Elevated:
            return "started elevated";
    }
    return "unknown";
}

const AgentOpSpec* FindAgentOpSpec(uint16_t op) {
    for (size_t index = 0; index < kOpTableSize; ++index) {
        if (static_cast<uint16_t>(kOpTable[index].op) == op)
            return &kOpTable[index];
    }
    return nullptr;
}

const AgentOpSpec* FindAgentOpSpec(AgentOp op) {
    return FindAgentOpSpec(static_cast<uint16_t>(op));
}

const char* AgentOpName(uint16_t op) {
    const AgentOpSpec* spec = FindAgentOpSpec(op);
    return spec ? spec->name : "unknown";
}

const AgentShape& AgentShapeFor(const AgentOpSpec& spec, AgentDirection direction) {
    return direction == AgentDirection::Request ? spec.request : spec.response;
}

std::string FormatAudioTrackRecord(const AgentAudioTrack& track) {
    return std::to_string(track.ordinal) + "|" + TrackToken(track.codec, "other", kMaxAudioTrackCodecBytes) + "|" +
           std::to_string(TrackNumber(track.channels, kMaxAudioTrackChannels)) + "|" +
           std::to_string(TrackNumber(track.sample_rate, kMaxAudioTrackSampleRate)) + "|" +
           TrackToken(track.language, "und", kMaxAudioTrackLanguageBytes) + "|" + TrackTitle(track.title);
}

bool ReadAudioTrackRecord(std::string_view record, AgentAudioTrack& out) {
    if (record.size() > kMaxAudioTrackBytes)
        return false;
    std::string_view parts[5];
    for (size_t index = 0; index < 5; ++index) {
        const size_t separator = record.find('|');
        if (separator == std::string_view::npos)
            return false;
        parts[index] = record.substr(0, separator);
        record.remove_prefix(separator + 1);
    }
    if (TrackTitle(record) != record)
        return false;
    if (!TrackDecimal(parts[0], static_cast<int64_t>(kMaxAudioTracks) - 1, out.ordinal) ||
        !TrackDecimal(parts[2], kMaxAudioTrackChannels, out.channels) ||
        !TrackDecimal(parts[3], kMaxAudioTrackSampleRate, out.sample_rate))
        return false;
    if (!TrackTokenFits(parts[1], kMaxAudioTrackCodecBytes) || !TrackTokenFits(parts[4], kMaxAudioTrackLanguageBytes))
        return false;
    out.codec = std::string(parts[1]);
    out.language = std::string(parts[4]);
    out.title = std::string(record);
    return true;
}

std::string FormatListEntryRecord(const AgentListEntry& entry) {
    const int64_t modified = entry.modified_unix_ms > 0 ? entry.modified_unix_ms : 0;
    return entry.name + "|" + std::to_string(entry.size) + "|" + (entry.file ? "F" : "D") + "|" +
           std::to_string(modified);
}

bool ReadListEntryRecord(std::string_view record, AgentListEntry& out) {
    std::string_view parts[4];
    for (size_t index = 0; index < 3; ++index) {
        const size_t separator = record.find('|');
        if (separator == std::string_view::npos)
            return false;
        parts[index] = record.substr(0, separator);
        record.remove_prefix(separator + 1);
    }
    parts[3] = record;
    if (parts[0].empty() || parts[0].size() > kMaxNameBytes || parts[3].find('|') != std::string_view::npos)
        return false;
    if (parts[2] != "F" && parts[2] != "D")
        return false;
    uint64_t numbers[2] = {0, 0};
    const std::string_view texts[2] = {parts[1], parts[3]};
    for (size_t index = 0; index < 2; ++index) {
        // 18 digits keep both values inside int64 and far past any file size or millisecond time a disk holds.
        if (texts[index].empty() || texts[index].size() > 18)
            return false;
        for (const char character : texts[index]) {
            if (character < '0' || character > '9')
                return false;
            numbers[index] = numbers[index] * 10 + static_cast<uint64_t>(character - '0');
        }
    }
    out.name.assign(parts[0]);
    out.size = numbers[0];
    out.file = parts[2] == "F";
    out.modified_unix_ms = static_cast<int64_t>(numbers[1]);
    return true;
}

AgentFrameHeader HeaderOf(const AgentFrame& frame) {
    return HeaderOf(frame.request_id, static_cast<uint16_t>(frame.op), static_cast<uint16_t>(frame.status));
}

AgentFrameHeader HeaderOf(uint32_t request_id, uint16_t op, uint16_t status) {
    AgentFrameHeader header;
    header.request_id = request_id;
    header.op = op;
    header.status = status;
    return header;
}

bool ValidateAgentFrameShape(const AgentFrame& frame, AgentDirection direction, AgentCodecError& error) {
    error = AgentCodecError::None;
    const AgentOpSpec* spec = FindAgentOpSpec(frame.op);
    if (!spec) {
        error = AgentCodecError::UnknownOp;
        return false;
    }
    const AgentShape& shape = AgentShapeFor(*spec, direction);
    // A request is a question and can never claim an outcome.
    if (direction == AgentDirection::Request && frame.status != AgentStatus::Ok) {
        error = AgentCodecError::RequestStatus;
        return false;
    }
    // The status, and not the op alone, decides what a reply has to contain: an Ok reply must carry the values its
    // op promises, and a reply that is not Ok carries its one sentence and an optional refusal-code field. Checking the
    // op's own row for every reply is what made the refusal of an op with a fielded reply shape unencodable - the agent
    // built a reply with no fields, open_for_read's reply row demanded two, and the session ended instead of the page
    // reading the sentence. One constant for every failed reply means no op, now or later, can have a refusal this
    // build cannot send or read.
    const bool failed_reply =
        direction == AgentDirection::Response && !AgentStatusIsOk(static_cast<uint16_t>(frame.status));
    const AgentShape& required = failed_reply ? kFailedReplyShape : shape;
    if (frame.fields.size() < required.min_fields || frame.fields.size() > required.max_fields) {
        error = AgentCodecError::FieldCount;
        return false;
    }
    if (frame.strings.size() < required.min_strings || frame.strings.size() > required.max_strings) {
        error = AgentCodecError::StringCount;
        return false;
    }
    size_t payload_bytes = kFrameHeaderBytes + frame.fields.size() * kFieldBytes;
    for (const std::string& text : frame.strings) {
        if (text.size() > required.max_string_bytes) {
            error = AgentCodecError::StringTooLong;
            return false;
        }
        if (!StringFits(required, text.size())) {
            error = AgentCodecError::StringTooShort;
            return false;
        }
        if (!IsUtf8(text)) {
            error = AgentCodecError::BadUtf8;
            return false;
        }
        payload_bytes += 4 + text.size();
    }
    if (payload_bytes > kMaxPayloadBytes) {
        error = AgentCodecError::FrameTooLarge;
        return false;
    }
    return true;
}

bool EncodeAgentFrame(const AgentFrame& frame, AgentDirection direction, std::string& out, AgentCodecError& error) {
    out.clear();
    if (!ValidateAgentFrameShape(frame, direction, error))
        return false;
    const size_t payload_bytes =
        kFrameHeaderBytes + frame.fields.size() * kFieldBytes +
        [&frame] {
            size_t total = 0;
            for (const std::string& text : frame.strings)
                total += 4 + text.size();
            return total;
        }();
    out.reserve(kFramePrefixBytes + payload_bytes);
    WriteU32(out, static_cast<uint32_t>(payload_bytes));
    WriteU32(out, frame.request_id);
    WriteU16(out, static_cast<uint16_t>(frame.op));
    WriteU16(out, static_cast<uint16_t>(frame.status));
    WriteU16(out, static_cast<uint16_t>(frame.fields.size()));
    WriteU16(out, static_cast<uint16_t>(frame.strings.size()));
    for (int64_t field : frame.fields)
        WriteI64(out, field);
    for (const std::string& text : frame.strings) {
        WriteU32(out, static_cast<uint32_t>(text.size()));
        out.append(text);
    }
    return true;
}

AgentFrame MakeAgentRefusal(const AgentFrameHeader& header, AgentStatus status, std::string_view message,
                            AgentRefusalCode code) {
    AgentFrame reply;
    reply.request_id = header.request_id;
    // An op the table does not carry cannot be named as a frame op; the hello envelope is the one every build
    // understands, and the status plus the sentence are what the caller reads anyway.
    const AgentOpSpec* spec = FindAgentOpSpec(header.op);
    reply.op = spec ? spec->op : AgentOp::Hello;
    reply.status = status;
    if (code != AgentRefusalCode::None)
        reply.fields.push_back(static_cast<int64_t>(code));
    // The sentence is the whole frame, so it is made to fit that shape here rather than left to the caller: cut on a
    // character boundary, and replaced by the generic line when the caller passed nothing or bytes that cannot be
    // UTF-8. A refusal that failed its own shape check would end the session it exists to keep alive.
    const std::string_view sentence = TruncateSentence(message);
    if (sentence.empty() || !IsUtf8(sentence))
        reply.strings.emplace_back(kPlainRefusalSentence);
    else
        reply.strings.emplace_back(sentence.data(), sentence.size());
    return reply;
}

AgentFrame MakeAgentPendingReply(const AgentFrame& request) {
    const AgentOpSpec* spec = FindAgentOpSpec(request.op);
    const char* sentence = spec ? spec->pending_sentence : "This action is not implemented in this build.";
    return MakeAgentRefusal(HeaderOf(request), AgentStatus::NotImplementedInThisBuild, sentence);
}

AgentFrame MakeAgentRequest(AgentOp op, uint32_t request_id) {
    AgentFrame frame;
    frame.request_id = request_id;
    frame.op = op;
    frame.status = AgentStatus::Ok;
    return frame;
}

void AgentFrameReader::Consume(size_t bytes) {
    consumed_ += bytes;
    if (consumed_ == buffer_.size()) {
        buffer_.clear();
        consumed_ = 0;
        return;
    }
    // Compact once the consumed prefix is the bulk of the buffer, so a session that reads many small frames does
    // not keep growing one string.
    if (consumed_ >= 64 * 1024 && consumed_ * 2 >= buffer_.size()) {
        buffer_.erase(0, consumed_);
        consumed_ = 0;
    }
}

bool AgentFrameReader::Append(std::string_view bytes, AgentCodecError& error) {
    error = AgentCodecError::None;
    if (failed_) {
        error = error_;
        return false;
    }
    buffer_.append(bytes.data(), bytes.size());
    const size_t available = buffer_.size() - consumed_;
    if (available >= kFramePrefixBytes) {
        const uint32_t claimed = ReadU32(buffer_.data() + consumed_);
        if (claimed > kMaxPayloadBytes) {
            // Refused, not truncated: the reader never waits for a frame it would have to buffer in full.
            failed_ = true;
            error_ = AgentCodecError::FrameTooLarge;
            error = error_;
            return false;
        }
    }
    if (available > kMaxPayloadBytes + kFramePrefixBytes) {
        failed_ = true;
        error_ = AgentCodecError::FrameTooLarge;
        error = error_;
        return false;
    }
    return true;
}

AgentDecodeResult AgentFrameReader::Next(AgentFrame& frame, AgentDirection direction) {
    AgentDecodeResult result;
    if (failed_) {
        result.outcome = AgentDecodeOutcome::Fatal;
        result.error = error_;
        return result;
    }
    const size_t available = buffer_.size() - consumed_;
    if (available < kFramePrefixBytes)
        return result;
    const char* base = buffer_.data() + consumed_;
    const uint32_t payload_bytes = ReadU32(base);
    if (payload_bytes > kMaxPayloadBytes) {
        failed_ = true;
        error_ = AgentCodecError::FrameTooLarge;
        result.outcome = AgentDecodeOutcome::Fatal;
        result.error = error_;
        return result;
    }
    if (payload_bytes < kFrameHeaderBytes) {
        // A payload shorter than the envelope it must contain cannot be answered: there are no counts to read.
        failed_ = true;
        error_ = AgentCodecError::Truncated;
        result.outcome = AgentDecodeOutcome::Fatal;
        result.error = error_;
        return result;
    }
    if (available < kFramePrefixBytes + payload_bytes)
        return result;  // MoreNeeded: the frame is still arriving

    const char* payload = base + kFramePrefixBytes;
    const uint32_t request_id = ReadU32(payload);
    const uint16_t op = ReadU16(payload + 4);
    const uint16_t status = ReadU16(payload + 6);
    const uint16_t field_count = ReadU16(payload + 8);
    const uint16_t string_count = ReadU16(payload + 10);
    result.header = HeaderOf(request_id, op, status);

    // Every refusal from here on is answerable, so the caller can report it and keep the session: the frame's own
    // bytes are consumed either way, which is what stops a refused frame from jamming the pipe.
    const auto refuse = [&](AgentCodecError error) {
        Consume(kFramePrefixBytes + payload_bytes);
        result.outcome = AgentDecodeOutcome::Refused;
        result.error = error;
        return result;
    };
    const AgentOpSpec* spec = FindAgentOpSpec(op);
    if (!spec)
        return refuse(AgentCodecError::UnknownOp);
    // The same status-keyed choice ValidateAgentFrameShape() makes, taken here before a single string byte is
    // copied: a reply that is not Ok is checked against the failed-reply shape only, so a bound that suits an Ok
    // reply's data can never refuse the sentence that explains its absence.
    const AgentShape& shape = direction == AgentDirection::Response && !AgentStatusIsOk(status)
                                  ? kFailedReplyShape
                                  : AgentShapeFor(*spec, direction);
    if (field_count > kMaxFields || string_count > kMaxStrings)
        return refuse(field_count > kMaxFields ? AgentCodecError::FieldCount : AgentCodecError::StringCount);

    const char* cursor = payload + kFrameHeaderBytes;
    size_t remaining = payload_bytes - kFrameHeaderBytes;
    if (remaining < static_cast<size_t>(field_count) * kFieldBytes)
        return refuse(AgentCodecError::Truncated);
    AgentFrame decoded;
    decoded.request_id = request_id;
    decoded.op = spec->op;
    decoded.status = static_cast<AgentStatus>(status);
    decoded.fields.reserve(field_count);
    for (uint16_t index = 0; index < field_count; ++index)
        decoded.fields.push_back(ReadI64(cursor + index * kFieldBytes));
    cursor += static_cast<size_t>(field_count) * kFieldBytes;
    remaining -= static_cast<size_t>(field_count) * kFieldBytes;

    decoded.strings.reserve(string_count);
    for (uint16_t index = 0; index < string_count; ++index) {
        if (remaining < 4)
            return refuse(AgentCodecError::Truncated);
        const uint32_t length = ReadU32(cursor);
        remaining -= 4;
        cursor += 4;
        // The claimed length is checked against the bytes that actually arrived and against the op's bound before
        // a single byte of it is copied, so no frame can make this allocation grow on a promise.
        if (length > remaining)
            return refuse(AgentCodecError::Truncated);
        if (!StringFits(shape, length))
            return refuse(length > shape.max_string_bytes ? AgentCodecError::StringTooLong
                                                          : AgentCodecError::StringTooShort);
        decoded.strings.emplace_back(cursor, length);
        cursor += length;
        remaining -= length;
    }
    if (remaining != 0)
        return refuse(AgentCodecError::TrailingBytes);

    AgentCodecError shape_error = AgentCodecError::None;
    if (!ValidateAgentFrameShape(decoded, direction, shape_error))
        return refuse(shape_error);

    frame = std::move(decoded);
    Consume(kFramePrefixBytes + payload_bytes);
    result.outcome = AgentDecodeOutcome::Frame;
    return result;
}

}  // namespace ce::frontend::agent
