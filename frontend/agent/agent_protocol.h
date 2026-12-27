// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The desktop-user agent's wire protocol (llm-wiki/webui.md, slice 1C, invariant 3).
//
// The tray process may run elevated, so every user-path action the page can ask for - reading a file, listing a
// folder, renaming, recycling, revealing, opening a file with its shell association, picking a folder, launching,
// thumbnails, media parsing, game discovery -
// has to run in a second process holding the desktop user's own token. That process is this executable started
// with --ce-webui-agent, and this file is the only description of what the two processes say to each other.
//
// A frame is a little-endian length prefix and then a fixed envelope: a request id, an op code, a status, a
// bounded list of signed 64-bit fields and a bounded list of UTF-8 strings with explicit lengths. There is no
// JSON here on purpose. A frame decodes into fixed fields whose bounds come from the op's table entry, so a length
// on the wire can never make either end allocate before it has been checked against the bytes that actually
// arrived: a frame over 4 MiB is refused rather than truncated, a string over its op's bound is refused, and an
// unknown op is refused with a name the log and the page can print.
//
// Both ends link this one implementation (frontend/agent/agent_protocol.cpp). There is no second codec and no
// hand-rolled mirror on either side, because two implementations of one protocol drift the moment one is edited.
//
// The envelope, byte for byte (all integers little endian):
//
//   frame    := u32 payload_bytes | payload                payload_bytes <= 4 MiB, refused and not truncated
//   payload  := u32 request_id | u16 op | u16 status | u16 field_count | u16 string_count
//               | i64 field[field_count] | string[string_count]
//   string   := u32 byte_length | byte utf8[byte_length]    no terminator, no interior NUL
//
// A request carries status 0 (Ok); a reply carries the outcome and, when the outcome is not Ok, exactly one string
// with the sentence the page shows. What each field of each op means is fixed by the table FindAgentOpSpec()
// returns, so a handler body can be added later without touching a frame byte.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ce::frontend::agent {

// The op codes are part of the wire format: append new ones, never renumber. Hello is the agent's first frame and
// carries the per-launch nonce the tray compares; the rest are the user-path actions the page can ask for.
enum class AgentOp : uint16_t {
    Hello = 0,
    OpenForRead = 1,
    ListFolder = 2,
    Rename = 3,
    Recycle = 4,
    Reveal = 5,
    PickFolder = 6,
    Launch = 7,
    Thumbnail = 8,
    ProbeMedia = 9,
    MediaSegment = 10,
    DiscoverGames = 11,
    // The ranking of one folder: what discover_games does for every record it finds, asked about one folder the person
    // picked. Appended rather than folded into discover_games, because its answer is a single executable and its
    // question carries no page.
    FindGameExecutable = 12,
    // Opening one file with the program Windows associates with it, as the desktop user: the action a double-click in
    // Explorer performs, and the one thing reveal is not. Appended, because reveal's three readers each already mean
    // "show it in a folder" by it and a flag on that row would be a second meaning for one op code.
    OpenExternal = 13,
    // The programs with a window on the desktop, for the Games page's "Running windows" (agent_windows.h). Appended: it
    // reads no path the wire names, so it shares no row with the file operations.
    ListWindows = 14,
};

// The outcome a reply carries. NotImplementedInThisBuild is the documented answer for every op this build does not
// perform yet: it is distinct from a refusal, so the page can say "could not read this file" with its own words
// instead of guessing at a failure, and the log names the op that has no body.
enum class AgentStatus : uint16_t {
    Ok = 0,
    NotImplementedInThisBuild = 1,
    Refused = 2,
    Unavailable = 3,  // answered by the tray itself: no agent process is running
    Internal = 4,
};

const char* AgentStatusName(AgentStatus status);
// Status 0 is the only value that means the work happened; the page treats everything else as a failure.
constexpr bool AgentStatusIsOk(uint16_t status) {
    return status == static_cast<uint16_t>(AgentStatus::Ok);
}

// What launch's field 0 carries. 0 is the only value this build performs: string 0 is the command line of a program,
// which the agent starts as its own user. Opening a URI through the shell (a `steam://` link) would be another value
// and is not built, so a page cannot ask for a shell verb by way of a flag nobody documented.
constexpr int64_t kLaunchFlagsProgram = 0;

// Why a frame was refused. Every value has a stable name that is safe to log and never contains wire data.
enum class AgentCodecError {
    None = 0,
    FrameTooLarge,   // the length prefix claims more than kMaxPayloadBytes: refused, not truncated
    Truncated,       // the stream ended, or the payload ended, before the frame it announced was complete
    UnknownOp,       // no table entry for this op code
    RequestStatus,   // a request carried a non-Ok status, or a reply carried a status a request could not have
    FieldCount,      // outside the counts the op declares
    StringCount,     // outside the counts the op declares
    StringTooLong,   // longer than the op's per-string bound, or longer than the frame that carries it
    StringTooShort,  // shorter than the op's minimum (an empty path, for instance)
    BadUtf8,         // not well-formed UTF-8, or it carries an interior NUL
    TrailingBytes,   // the payload is longer than its own counts and strings account for
};

const char* AgentCodecErrorName(AgentCodecError error);

// Caps. They are part of the contract: the reader refuses rather than grows, and the op table can only narrow them.
constexpr uint32_t kMaxPayloadBytes = 4u * 1024u * 1024u;  // 4 MiB, the whole frame's payload
constexpr size_t kFramePrefixBytes = 4;
constexpr size_t kFrameHeaderBytes = 12;  // request id, op, status, field count, string count
constexpr size_t kMaxFields = 8;
// The bound is list_folder's: a page of a folder is one string per entry, and a listing of a library with thousands of
// files costs one round trip per page. Every other op has a bound of its own far below it.
constexpr size_t kMaxStrings = 256;
constexpr size_t kFieldBytes = 8;  // one field on the wire: a signed 64-bit value
// 32767 UTF-16 code units - the longest Windows path - is at most 3 UTF-8 bytes each once it is UTF-8.
constexpr uint32_t kMaxPathBytes = 3u * 32767u;
// PickFolder flags: 0 = folder, 1 = program (*.exe), 2 = dynamic-link library (*.dll).
constexpr int64_t kPickProgram = 1;
constexpr int64_t kPickDll = 2;
constexpr uint32_t kMaxNameBytes = 1024;
constexpr uint32_t kMaxNonceHexBytes = 64;
constexpr uint32_t kMaxSentenceBytes = 1024;
// How many entries one list_folder page carries: the reply's strings are the folder plus one entry record each. A record
// holds one name (at most 255 UTF-16 units, 765 bytes) and three numbers, so a full page is about 250 KB at the most.
constexpr int64_t kMaxFolderPageEntries = static_cast<int64_t>(kMaxStrings) - 1;
// A discover_games page carries two strings per game - the record and the display name. A record may be as long as two
// paths, so the frame's payload bound is what fixes the page size (the static_assert below): eight games is the most
// one reply can promise, whatever its caller asks for.
constexpr size_t kMaxGamePageEntries = 8;
// How many programs one list_windows reply names, one string each.
constexpr size_t kMaxWindowEntries = 16;
// How many audio tracks probe_media reports, and therefore the largest track ordinal media_segment accepts: one number
// for both rows, so a page can never be offered a track the segmenter refuses. A recording with more tracks than this
// reports its first kMaxAudioTracks - truncated, not refused, because a page that can play seven of nine tracks is
// better than a page that says nothing.
constexpr size_t kMaxAudioTracks = 8;
// The longest audio-track record probe_media answers: "ordinal|codec|channels|sample_rate|language|title", where the codec
// is one lower-case token, the language an ISO 639 tag and the title the file's own words for the track. Bounded here because the page's own label is built from it, and
// both ends read one record at a time through AgentAudioTrack below rather than through bounds of their own.
constexpr uint32_t kMaxAudioTrackBytes = 192;
// The widest part each of a record's tokens may have. A channel count or a sample rate of 0 is the record's own way of
// saying the file did not name one, which is a real answer for a container that leaves its layout to the decoder.
constexpr int64_t kMaxAudioTrackChannels = 64;
constexpr int64_t kMaxAudioTrackSampleRate = 768000;
constexpr size_t kMaxAudioTrackCodecBytes = 32;
constexpr size_t kMaxAudioTrackLanguageBytes = 15;
constexpr size_t kMaxAudioTrackTitleBytes = 120;
// One record's arithmetic maximum - the ordinal (one digit: kMaxAudioTracks is 8), the codec, the channel count (two
// digits, 0..64), the sample rate (six, 0..768000), the language tag, the title and the five separators - so a record
// this build writes always fits the bound the page's label is measured against.
constexpr size_t kMaxAudioTrackRecordBytes = 1 + 1 + kMaxAudioTrackCodecBytes + 1 + 2 + 1 + 6 + 1 +
                                             kMaxAudioTrackLanguageBytes + 1 + kMaxAudioTrackTitleBytes;
static_assert(kMaxAudioTracks <= 8, "an audio-track ordinal must be one decimal digit");
static_assert(kMaxAudioTrackRecordBytes <= kMaxAudioTrackBytes,
              "one audio-track record must fit the bound the page's label is built from");
// probe_media's reply is the path, the container and one record per audio track, so the track bound - not the frame's
// string count - is what fixes it: 2 + kMaxAudioTracks strings of at most kMaxPathBytes each are far inside one frame.
static_assert(2 + kMaxAudioTracks <= kMaxStrings, "probe_media's reply must fit the frame's string count");
// One record: the executable, the selector, the launcher's name, the start command and the three separators between
// them. A start command is at most another quoted path, and the slack covers the launcher's name, the quotes and the
// separators, so a record that fits here always fits the frame that carries it.
constexpr uint32_t kMaxGameRecordBytes = 2 * kMaxPathBytes + kMaxNameBytes + 64;
// A maximal page as arithmetic rather than as a check the body has to run: two strings per game, each a four-byte
// length and at most kMaxGameRecordBytes of text, plus the envelope the reply's six fields need. Eight of those are far
// inside kMaxPayloadBytes, so no page this table
// admits can ever be shortened to fit a frame.
static_assert(kFrameHeaderBytes + 6 * kFieldBytes + kMaxGamePageEntries * 2 * (4 + kMaxGameRecordBytes) <=
                  kMaxPayloadBytes,
              "a maximal discover_games page must fit one frame");
// The same for a full list_folder page: the canonical folder and one record per entry, each a name and three numbers.
static_assert(kFrameHeaderBytes + 3 * kFieldBytes + (4 + kMaxPathBytes) +
                      static_cast<size_t>(kMaxFolderPageEntries) * (4 + kMaxNameBytes + 64) <=
                  kMaxPayloadBytes,
              "a maximal list_folder page must fit one frame");
// The per-launch nonce is 16 random bytes, so the --nonce argument is exactly 32 hex characters. Both ends check
// that number: the tray generates it and the agent refuses a line that does not carry it.
constexpr size_t kNonceBytes = 16;

// One op's shape in one direction. Counts are exact bounds, not hints: a frame outside them is refused before any
// of it is copied, and the string bounds apply to every string in that frame. `min_string_bytes` exists because an
// empty string is data for one op (a cancelled dialog) and a missing path for another.
struct AgentShape {
    uint16_t min_fields = 0;
    uint16_t max_fields = 0;
    uint16_t min_strings = 0;
    uint16_t max_strings = 0;
    uint32_t min_string_bytes = 0;
    uint32_t max_string_bytes = 0;
};

// Optional field 0 on a failed reply: 0 (or absent) means no machine-readable reason beyond status and sentence;
// non-zero values name a specific refusal the caller acts on directly rather than parsing prose.
enum class AgentRefusalCode : int64_t {
    None = 0,
    SegmentTooLarge = 1,  // media_segment: piece exceeded kMaxSegmentBytes; caller should split into smaller pieces
    NotFound = 2,         // a path op: nothing stands at the path, which a listing can answer as an empty folder
    StillWorking = 3,     // thumbnail: the picture is still being built; the same request again collects it
    NotStarted = 4,       // thumbnail: every build slot is taken, so nothing was begun; ask the very same again
};

// The shape of every reply whose status is not Ok: zero or one field (optional AgentRefusalCode in field 0) and
// exactly one string, the sentence the page shows. A reply that refuses did not do the work, so it carries none of the
// values the op's own reply shape promises - and because this shape is one constant rather than a column of the op
// table, an op added later cannot have a refusal this build is unable to encode or to read. The sentence itself is
// bounded like any other string, and must be at least one byte, because a failure that says nothing leaves the page
// guessing.
constexpr AgentShape kFailedReplyShape = {0, 1, 1, 1, 1, kMaxSentenceBytes};

enum class AgentDirection {
    Request,   // the tray asks, the agent answers (and the agent's hello is a request too)
    Response,  // the answering side
};

struct AgentOpSpec {
    AgentOp op;
    const char* name;  // stable wire name, used by logs and the page's error map
    AgentShape request;
    AgentShape response;
    // What this build answers instead of performing the op. Only ops without a handler use it.
    const char* pending_sentence;
};

// The table. A null return means the op code is not in this build's table at all.
const AgentOpSpec* FindAgentOpSpec(uint16_t op);
const AgentOpSpec* FindAgentOpSpec(AgentOp op);
// The op's stable name, or "unknown" for a code the table does not carry.
const char* AgentOpName(uint16_t op);
const AgentShape& AgentShapeFor(const AgentOpSpec& spec, AgentDirection direction);

// One audio track as probe_media reports it and as media_segment takes it back: the ordinal that field 4 accepts, the
// codec's libavcodec name, the channel count, the sample rate and the file's language tag. One struct and one pair of
// functions rather than a format both ends write out for themselves, because a record the probe answers and the page
// cannot read is a recording the page cannot open at all.
struct AgentAudioTrack {
    int64_t ordinal = 0;
    std::string codec;
    int64_t channels = 0;     // 0: the file named no layout
    int64_t sample_rate = 0;  // 0: the file named no rate
    std::string language;
    std::string title;  // "" when the file names none
};

// One record as "ordinal|codec|channels|sample_rate|language|title". The title is free text, so it comes last and is
// written without control characters, as "" when it is no valid UTF-8, and cut at a character boundary. Any other part
// that is not a token of the record's own alphabet - empty, too long, an ASCII byte outside letters, digits, '_', '-'
// and '.' - is written as its fallback ("other" for the codec, "und" for the language, 0 for a number outside its
// bound), which is what keeps a record unambiguous and inside kMaxAudioTrackBytes. A track whose parts are all outside what a record can say therefore still gets a record, because
// the ordinal a page hands back is the position of the track in the file and a missing record would shift the rest.
std::string FormatAudioTrackRecord(const AgentAudioTrack& track);

// Reads what FormatAudioTrackRecord wrote, and nothing else: exactly six parts - everything after the fifth separator is
// the title - the ordinal inside kMaxAudioTracks, the codec and the language tokens of the record's alphabet and inside
// their bounds, both numbers in 0..their bound, and a title that is valid UTF-8 without control characters.
// False for anything else - a record this build did not write is a frame it cannot read rather than a guess.
bool ReadAudioTrackRecord(std::string_view record, AgentAudioTrack& out);

// One entry of a list_folder page: the leaf name, the bytes a file holds (0 for a folder), whether it is a file, and
// its last write time in Unix milliseconds (0 when the file system reports none at or after 1970). One struct and one
// pair of functions for the agent that writes the record and every route that reads it, because three hand-written
// copies of the parser is how a field added on one end becomes a page the other end refuses.
struct AgentListEntry {
    std::string name;
    uint64_t size = 0;
    bool file = false;
    int64_t modified_unix_ms = 0;
};

// One record as "name|size|F|modified" for a file or "name|size|D|modified" for a folder. The name must not hold '|',
// which Windows forbids in a name; the agent leaves such an entry out of its page rather than writing it.
std::string FormatListEntryRecord(const AgentListEntry& entry);

// Reads what FormatListEntryRecord wrote, and nothing else: exactly four parts, a non-empty name, a decimal size and
// time, and "F" or "D". False for anything else - a record this build did not write is a frame it cannot read.
bool ReadListEntryRecord(std::string_view record, AgentListEntry& out);

// What was readable of a frame even when the rest of it was not: enough to answer a refusal instead of dropping it.
struct AgentFrameHeader {
    uint32_t request_id = 0;
    uint16_t op = 0;
    uint16_t status = 0;
};

// One decoded frame. `op` is only meaningful once FindAgentOpSpec found it, which the decoder guarantees.
struct AgentFrame {
    uint32_t request_id = 0;
    AgentOp op = AgentOp::Hello;
    AgentStatus status = AgentStatus::Ok;
    std::vector<int64_t> fields;
    std::vector<std::string> strings;
};

AgentFrameHeader HeaderOf(const AgentFrame& frame);
// The same header, built from an op code that may not be in the table.
AgentFrameHeader HeaderOf(uint32_t request_id, uint16_t op, uint16_t status);

// Checks the frame against the shape its op and status call for: an Ok reply and every request against the op's
// own row, a reply that is not Ok against kFailedReplyShape alone, because its sentence is the whole of what it
// says and no op's reply row has anything to do with it. The encoder and the decoder call this one function, so the
// two ends cannot disagree about what a valid frame is, and a refusal built by MakeAgentRefusal() always passes.
bool ValidateAgentFrameShape(const AgentFrame& frame, AgentDirection direction, AgentCodecError& error);

// Serialises `frame` as prefix and payload. Returns false and sets `error` when the frame does not fit its op's
// shape; nothing is written in that case.
bool EncodeAgentFrame(const AgentFrame& frame, AgentDirection direction, std::string& out, AgentCodecError& error);

// Returns the refusal code carried in a failed reply's optional field 0, or None when absent.
inline AgentRefusalCode AgentRefusalCodeOf(const AgentFrame& frame) {
    if (frame.fields.empty())
        return AgentRefusalCode::None;
    return static_cast<AgentRefusalCode>(frame.fields[0]);
}

// A reply that refuses `header`, naming `message` in its single string and carrying `code` in field 0 when non-None.
// Used by both ends for every refusal that is answerable, so a refusal always reaches the page as a status and a
// sentence rather than a dropped pipe.
AgentFrame MakeAgentRefusal(const AgentFrameHeader& header, AgentStatus status, std::string_view message,
                            AgentRefusalCode code = AgentRefusalCode::None);
// The documented "not implemented in this build" answer for `request`.
AgentFrame MakeAgentPendingReply(const AgentFrame& request);
// An empty request for `op`; the caller fills the fields and strings its op declares.
AgentFrame MakeAgentRequest(AgentOp op, uint32_t request_id);

enum class AgentDecodeOutcome {
    Frame,       // `frame` is filled and the bytes were consumed
    MoreNeeded,  // the frame is not complete yet; nothing was consumed
    Refused,     // invalid, but the header was readable: the caller may answer with `error` and keep serving
    Fatal,       // over the limit or cut in half: the caller ends the session, `error` says why
};

struct AgentDecodeResult {
    AgentDecodeOutcome outcome = AgentDecodeOutcome::MoreNeeded;
    AgentCodecError error = AgentCodecError::None;
    AgentFrameHeader header;
};

// Incremental reader: append what arrived, ask for the next frame. The buffer never exceeds one maximum frame, so
// a peer that announces four megabytes and sends nothing costs four bytes of buffer per read, not four megabytes.
class AgentFrameReader {
public:
    AgentFrameReader() = default;
    AgentFrameReader(const AgentFrameReader&) = delete;
    AgentFrameReader& operator=(const AgentFrameReader&) = delete;

    // Appends what arrived. False and `error` when the prefix already claims more than one frame may be, or when
    // the buffer would grow past one maximum frame; the reader then latches that failure.
    bool Append(std::string_view bytes, AgentCodecError& error);
    AgentDecodeResult Next(AgentFrame& frame, AgentDirection direction);
    bool failed() const { return failed_; }
    AgentCodecError error() const { return error_; }
    // Bytes buffered but not yet consumed: a caller that ends the session reports it, and a test reads it.
    size_t buffered() const { return buffer_.size() - consumed_; }

private:
    void Consume(size_t bytes);

    std::string buffer_;
    size_t consumed_ = 0;
    bool failed_ = false;
    AgentCodecError error_ = AgentCodecError::None;
};

// The agent process's own exit code. The tray logs it, so a crash and an orderly refusal read differently in the
// log, and the number is stable enough for a bug report to name. 0 and 2..7 never collide with a Windows crash code.
enum class AgentExitCode : int {
    Ok = 0,
    ArgumentError = 2,    // --pipe/--nonce/--parent missing or malformed
    PipeUnavailable = 3,  // the named pipe could not be opened
    HandshakeRefused = 4, // the tray refused the nonce or the image
    ProtocolError = 5,    // the pipe broke or carried a frame that could not be decoded
    ParentExited = 6,     // the --parent process ended
    Elevated = 7,         // started with an elevated token: it would not be the desktop user
};

const char* AgentExitCodeName(int code);

}  // namespace ce::frontend::agent
