// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The desktop-user agent's wire codec (llm-wiki/webui.md, slice 1C). A frame arrives from another process, so the
// length prefix, every count, every string bound and the UTF-8 rule are exactly the parts that must hold on bytes
// this side did not write. The layout test pins the envelope byte for byte: a decoder that agreed with its own
// encoder but not with the other end's would pass every round trip.
#include "frontend/agent/agent_protocol.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <vector>

namespace {

using ce::frontend::agent::AgentCodecError;
using ce::frontend::agent::AgentDecodeOutcome;
using ce::frontend::agent::AgentDecodeResult;
using ce::frontend::agent::AgentDirection;
using ce::frontend::agent::AgentFrame;
using ce::frontend::agent::AgentFrameReader;
using ce::frontend::agent::AgentOp;
using ce::frontend::agent::AgentStatus;
using ce::frontend::agent::kMaxFields;
using ce::frontend::agent::kMaxGamePageEntries;
using ce::frontend::agent::kMaxGameRecordBytes;
using ce::frontend::agent::kMaxPayloadBytes;
using ce::frontend::agent::kMaxPathBytes;
using ce::frontend::agent::kMaxSentenceBytes;
using ce::frontend::agent::kMaxStrings;

const std::vector<AgentOp>& AllOps() {
    static const std::vector<AgentOp> ops = {
        AgentOp::Hello,        AgentOp::OpenForRead, AgentOp::ListFolder,  AgentOp::Rename,
        AgentOp::Recycle,      AgentOp::Reveal,     AgentOp::PickFolder,  AgentOp::Launch,
        AgentOp::Thumbnail,    AgentOp::ProbeMedia, AgentOp::MediaSegment, AgentOp::DiscoverGames,
        AgentOp::FindGameExecutable, AgentOp::OpenExternal,
    };
    return ops;
}

bool Encode(const AgentFrame& frame, AgentDirection direction, std::string& bytes) {
    AgentCodecError error = AgentCodecError::None;
    return ce::frontend::agent::EncodeAgentFrame(frame, direction, bytes, error);
}

// A frame that satisfies `shape`: the smallest legal counts, one byte per string. The caller sets the op.
AgentFrame FrameFor(const ce::frontend::agent::AgentShape& shape) {
    AgentFrame frame;
    frame.request_id = 42;
    frame.status = AgentStatus::Ok;
    for (uint16_t index = 0; index < shape.min_fields; ++index)
        frame.fields.push_back(index);
    const size_t string_bytes = std::max<size_t>(shape.min_string_bytes, 1);
    for (uint16_t index = 0; index < shape.min_strings; ++index)
        frame.strings.emplace_back(string_bytes, 'p');
    return frame;
}

// Feeds `bytes` to a fresh reader and returns every frame it produced, or stops at the first non-frame outcome.
std::vector<AgentFrame> DecodeAll(std::string_view bytes, AgentDirection direction, AgentCodecError& error) {
    std::vector<AgentFrame> frames;
    AgentFrameReader reader;
    error = AgentCodecError::None;
    if (!reader.Append(bytes, error))
        return frames;
    for (;;) {
        AgentFrame frame;
        const AgentDecodeResult result = reader.Next(frame, direction);
        if (result.outcome == AgentDecodeOutcome::MoreNeeded)
            break;
        if (result.outcome != AgentDecodeOutcome::Frame) {
            error = result.error;
            break;
        }
        frames.push_back(frame);
    }
    return frames;
}

// One frame, encoded from `frame`, with the prefix and envelope the format specifies.
std::string FrameBytes(uint32_t request_id, uint16_t op, uint16_t status, const std::vector<int64_t>& fields,
                       const std::vector<std::string>& strings) {
    std::string bytes;
    const auto push16 = [&bytes](uint16_t value) {
        bytes.push_back(static_cast<char>(value & 0xFF));
        bytes.push_back(static_cast<char>((value >> 8) & 0xFF));
    };
    const auto push32 = [&bytes](uint32_t value) {
        for (int shift = 0; shift < 32; shift += 8)
            bytes.push_back(static_cast<char>((value >> shift) & 0xFF));
    };
    uint32_t payload = 12 + static_cast<uint32_t>(fields.size()) * 8;
    for (const std::string& text : strings)
        payload += 4 + static_cast<uint32_t>(text.size());
    push32(payload);
    push32(request_id);
    push16(op);
    push16(status);
    push16(static_cast<uint16_t>(fields.size()));
    push16(static_cast<uint16_t>(strings.size()));
    for (const int64_t field : fields) {
        for (int shift = 0; shift < 64; shift += 8)
            bytes.push_back(static_cast<char>((static_cast<uint64_t>(field) >> shift) & 0xFF));
    }
    for (const std::string& text : strings) {
        push32(static_cast<uint32_t>(text.size()));
        bytes.append(text);
    }
    return bytes;
}

TEST(WebUiAgentProtocol, AListEntryRecordRoundTripsAndRefusesWhatItDidNotWrite) {
    using ce::frontend::agent::AgentListEntry;
    using ce::frontend::agent::FormatListEntryRecord;
    using ce::frontend::agent::ReadListEntryRecord;
    AgentListEntry file;
    file.name = "capture.mkv";
    file.size = 734003200;
    file.file = true;
    file.modified_unix_ms = 1765012345678;
    EXPECT_EQ(FormatListEntryRecord(file), "capture.mkv|734003200|F|1765012345678");
    AgentListEntry read;
    ASSERT_TRUE(ReadListEntryRecord(FormatListEntryRecord(file), read));
    EXPECT_EQ(read.name, file.name);
    EXPECT_EQ(read.size, file.size);
    EXPECT_TRUE(read.file);
    EXPECT_EQ(read.modified_unix_ms, file.modified_unix_ms);
    // A folder, and a time before 1970 that the file system reported: written as 0, "no time".
    AgentListEntry folder;
    folder.name = "sub";
    folder.modified_unix_ms = -5;
    EXPECT_EQ(FormatListEntryRecord(folder), "sub|0|D|0");
    // The three-part record of an older build, a fifth part, an empty name, a kind that is neither, and digits that
    // are not digits are all frames this build cannot read.
    for (const char* bad : {"a|1|F", "a|1|F|2|3", "|1|F|2", "a|1|X|2", "a|x|F|2", "a|1|F|", "a|1|F|-2",
                            "a|1234567890123456789|F|2"})
        EXPECT_FALSE(ReadListEntryRecord(bad, read)) << bad;
}

TEST(WebUiAgentProtocol, PinsTheEnvelopeByteForByte) {
    const std::string nonce(32, 'a');
    AgentFrame hello;
    hello.request_id = 7;
    hello.op = AgentOp::Hello;
    hello.status = AgentStatus::Ok;
    hello.strings.push_back(nonce);
    std::string encoded;
    ASSERT_TRUE(Encode(hello, AgentDirection::Request, encoded));

    // 4 length + 4 request id + 2 op + 2 status + 2 field count + 2 string count + 4 string length + 32 bytes.
    const std::string expected =
        std::string("\x30\x00\x00\x00"  // payload length 48
                    "\x07\x00\x00\x00"  // request id 7
                    "\x00\x00"          // op 0 = hello
                    "\x00\x00"          // status 0 = ok
                    "\x00\x00"          // no fields
                    "\x01\x00"          // one string
                    "\x20\x00\x00\x00",
                    20) +
        nonce;
    EXPECT_EQ(encoded, expected);

    AgentCodecError error = AgentCodecError::None;
    const std::vector<AgentFrame> frames = DecodeAll(encoded, AgentDirection::Request, error);
    ASSERT_EQ(frames.size(), 1u);
    EXPECT_EQ(error, AgentCodecError::None);
    EXPECT_EQ(frames[0].request_id, 7u);
    EXPECT_EQ(frames[0].op, AgentOp::Hello);
    EXPECT_EQ(frames[0].strings.size(), 1u);
    EXPECT_EQ(frames[0].strings[0], nonce);
}

TEST(WebUiAgentProtocol, RoundTripsEveryOpInBothDirections) {
    for (const AgentOp op : AllOps()) {
        const auto* spec = ce::frontend::agent::FindAgentOpSpec(op);
        ASSERT_NE(spec, nullptr) << "op " << static_cast<uint16_t>(op) << " has no table entry";
        for (const AgentDirection direction : {AgentDirection::Request, AgentDirection::Response}) {
            AgentFrame frame = FrameFor(ce::frontend::agent::AgentShapeFor(*spec, direction));
            frame.op = op;
            std::string bytes;
            ASSERT_TRUE(Encode(frame, direction, bytes)) << spec->name;
            AgentCodecError error = AgentCodecError::None;
            const std::vector<AgentFrame> frames = DecodeAll(bytes, direction, error);
            ASSERT_EQ(frames.size(), 1u) << spec->name;
            EXPECT_EQ(error, AgentCodecError::None) << spec->name;
            EXPECT_EQ(frames[0].op, op);
            EXPECT_EQ(frames[0].request_id, frame.request_id);
            EXPECT_EQ(frames[0].fields, frame.fields);
            EXPECT_EQ(frames[0].strings, frame.strings);
        }
    }
}

TEST(WebUiAgentProtocol, RoundTripsAPageOfEightGamesAndRefusesTheNinth) {
    // The page a discover_games reply carries: two strings per game - the record and the display name beside it - so
    // eight games are the op's own sixteen strings, and a ninth game is a frame this build must refuse rather than
    // send short. The records are the shape the body builds: five parts joined by '|'.
    AgentFrame page;
    page.request_id = 77;
    page.op = AgentOp::DiscoverGames;
    page.fields = {0, static_cast<int64_t>(kMaxGamePageEntries), 0, 0,
                   static_cast<int64_t>(kMaxGamePageEntries), 1};
    for (size_t index = 0; index < kMaxGamePageEntries; ++index) {
        const std::string exe = "C:\\Games\\Game" + std::to_string(index) + "\\game.exe";
        page.strings.push_back(exe + "|game.exe|steam|safe|EasyAntiCheat.exe");
        page.strings.push_back("Game " + std::to_string(index) + " | the | one");
    }
    ASSERT_EQ(page.strings.size(), 2 * kMaxGamePageEntries);
    for (const std::string& text : page.strings)
        ASSERT_LE(text.size(), kMaxGameRecordBytes);

    std::string bytes;
    AgentCodecError error = AgentCodecError::None;
    ASSERT_TRUE(Encode(page, AgentDirection::Response, bytes))
        << ce::frontend::agent::AgentCodecErrorName(error);
    const std::vector<AgentFrame> frames = DecodeAll(bytes, AgentDirection::Response, error);
    ASSERT_EQ(frames.size(), 1u);
    EXPECT_EQ(error, AgentCodecError::None);
    EXPECT_EQ(frames[0].fields, page.fields);
    EXPECT_EQ(frames[0].strings, page.strings);

    // One game more than a frame may carry: a seventeenth string is not a page this build can promise, so it is
    // refused by name instead of being cut down. A page carrying fewer entries than its own fields announce would be a
    // page the other end cannot detect.
    AgentFrame ninth = page;
    ninth.strings.push_back("C:\\Games\\Game8\\game.exe|game.exe|steam|none|");
    ninth.strings.push_back("Game 8");
    EXPECT_FALSE(ce::frontend::agent::ValidateAgentFrameShape(ninth, AgentDirection::Response, error));
    EXPECT_EQ(error, AgentCodecError::StringCount);
    std::string refused;
    EXPECT_FALSE(Encode(ninth, AgentDirection::Response, refused));
    EXPECT_TRUE(refused.empty());
}

TEST(WebUiAgentProtocol, RefusesAFrameOverTheLimitInsteadOfTruncatingIt) {
    const uint32_t over_limit = kMaxPayloadBytes + 1;
    std::string prefix;
    for (int shift = 0; shift < 32; shift += 8)
        prefix.push_back(static_cast<char>((over_limit >> shift) & 0xFF));
    AgentFrameReader reader;
    AgentCodecError error = AgentCodecError::None;
    EXPECT_FALSE(reader.Append(prefix, error));
    EXPECT_EQ(error, AgentCodecError::FrameTooLarge);
    EXPECT_TRUE(reader.failed());

    AgentFrame frame;
    const AgentDecodeResult result = reader.Next(frame, AgentDirection::Request);
    EXPECT_EQ(result.outcome, AgentDecodeOutcome::Fatal);
    EXPECT_EQ(result.error, AgentCodecError::FrameTooLarge);

    // Exactly at the limit is not over it: the reader waits for the frame instead of refusing it.
    const uint32_t at_limit = kMaxPayloadBytes;
    std::string allowed_prefix;
    for (int shift = 0; shift < 32; shift += 8)
        allowed_prefix.push_back(static_cast<char>((at_limit >> shift) & 0xFF));
    AgentFrameReader allowed;
    EXPECT_TRUE(allowed.Append(allowed_prefix, error));
    const AgentDecodeResult waiting = allowed.Next(frame, AgentDirection::Request);
    EXPECT_EQ(waiting.outcome, AgentDecodeOutcome::MoreNeeded);
    EXPECT_EQ(allowed.buffered(), 4u);
    // The buffer holds the four announced bytes, not the four megabytes the prefix claims.
    EXPECT_LT(allowed.buffered(), 64u);
}

TEST(WebUiAgentProtocol, RefusesAFrameShorterThanItsEnvelope) {
    const std::string bytes = std::string("\x04\x00\x00\x00", 4) + std::string("\x00\x00\x00\x00", 4);
    AgentFrameReader reader;
    AgentCodecError error = AgentCodecError::None;
    ASSERT_TRUE(reader.Append(bytes, error));
    AgentFrame frame;
    const AgentDecodeResult result = reader.Next(frame, AgentDirection::Request);
    EXPECT_EQ(result.outcome, AgentDecodeOutcome::Fatal);
    EXPECT_EQ(result.error, AgentCodecError::Truncated);
}

TEST(WebUiAgentProtocol, RefusesAnUnknownOpByName) {
    const std::string bytes = FrameBytes(9, 9999, 0, {}, {std::string("p")});
    AgentFrameReader reader;
    AgentCodecError error = AgentCodecError::None;
    ASSERT_TRUE(reader.Append(bytes, error));
    AgentFrame frame;
    const AgentDecodeResult result = reader.Next(frame, AgentDirection::Request);
    EXPECT_EQ(result.outcome, AgentDecodeOutcome::Refused);
    EXPECT_EQ(result.error, AgentCodecError::UnknownOp);
    // The header was readable, which is what lets the caller answer instead of dropping the pipe.
    EXPECT_EQ(result.header.request_id, 9u);
    EXPECT_EQ(result.header.op, 9999u);
    EXPECT_STREQ(ce::frontend::agent::AgentCodecErrorName(result.error), "unknown_op");
    EXPECT_STREQ(ce::frontend::agent::AgentOpName(9999), "unknown");
    // A refused frame is consumed, so the session can keep serving after answering it.
    EXPECT_EQ(reader.buffered(), 0u);
}

TEST(WebUiAgentProtocol, RefusesAStringOverItsOpsBound) {
    const std::string too_long(kMaxPathBytes + 1, 'p');
    const std::string bytes = FrameBytes(1, static_cast<uint16_t>(AgentOp::OpenForRead), 0, {0}, {too_long});
    AgentFrameReader reader;
    AgentCodecError error = AgentCodecError::None;
    ASSERT_TRUE(reader.Append(bytes, error));
    AgentFrame frame;
    const AgentDecodeResult result = reader.Next(frame, AgentDirection::Request);
    EXPECT_EQ(result.outcome, AgentDecodeOutcome::Refused);
    EXPECT_EQ(result.error, AgentCodecError::StringTooLong);
}

TEST(WebUiAgentProtocol, RefusesAClaimedStringLongerThanTheFrame) {
    // A four-byte string length promising a megabyte in a frame that is forty bytes long.
    std::string bytes;
    const auto push32 = [&bytes](uint32_t value) {
        for (int shift = 0; shift < 32; shift += 8)
            bytes.push_back(static_cast<char>((value >> shift) & 0xFF));
    };
    push32(12 + 4 + 4 + 4);  // payload: header, one field, a string length + four bytes
    push32(3);               // request id
    bytes.push_back(static_cast<char>(static_cast<uint16_t>(AgentOp::OpenForRead) & 0xFF));
    bytes.push_back(0);
    bytes.push_back(0);  // status
    bytes.push_back(0);
    bytes.push_back(1);  // one field
    bytes.push_back(0);
    bytes.push_back(1);  // one string
    bytes.push_back(0);
    for (int index = 0; index < 8; ++index)
        bytes.push_back(0);  // the field
    push32(1024 * 1024);     // the claimed string length
    bytes.append(4, 'p');    // the bytes that actually arrived
    AgentFrameReader reader;
    AgentCodecError error = AgentCodecError::None;
    ASSERT_TRUE(reader.Append(bytes, error));
    AgentFrame frame;
    const AgentDecodeResult result = reader.Next(frame, AgentDirection::Request);
    EXPECT_EQ(result.outcome, AgentDecodeOutcome::Refused);
    EXPECT_EQ(result.error, AgentCodecError::Truncated);
}

TEST(WebUiAgentProtocol, RefusesAMalformedEnvelope) {
    const struct Case {
        std::string bytes;
        AgentCodecError expected;
        const char* what;
    } cases[] = {
        // A request may not claim an outcome.
        {FrameBytes(1, static_cast<uint16_t>(AgentOp::OpenForRead), 2, {0}, {std::string("p")}),
         AgentCodecError::RequestStatus, "a request with a status"},
        // Two fields where the op declares one.
        {FrameBytes(1, static_cast<uint16_t>(AgentOp::OpenForRead), 0, {0, 0}, {std::string("p")}),
         AgentCodecError::FieldCount, "an extra field"},
        // No string where the op declares a path.
        {FrameBytes(1, static_cast<uint16_t>(AgentOp::OpenForRead), 0, {0}, {}), AgentCodecError::StringCount,
         "a missing path"},
        // An empty path is not a path.
        {FrameBytes(1, static_cast<uint16_t>(AgentOp::OpenForRead), 0, {0}, {std::string()}),
         AgentCodecError::StringTooShort, "an empty path"},
        // A lone continuation byte where a lead byte belongs.
        {FrameBytes(1, static_cast<uint16_t>(AgentOp::OpenForRead), 0, {0}, {std::string("\x80", 1)}),
         AgentCodecError::BadUtf8, "a bare continuation byte"},
        {FrameBytes(1, static_cast<uint16_t>(AgentOp::OpenForRead), 0, {0}, {std::string("a\0b", 3)}),
         AgentCodecError::BadUtf8, "an interior NUL"},
        // Overlong encoding of "/": two bytes where one would do.
        {FrameBytes(1, static_cast<uint16_t>(AgentOp::OpenForRead), 0, {0}, {std::string("\xC0\xAF", 2)}),
         AgentCodecError::BadUtf8, "an overlong form"},
    };
    for (const Case& item : cases) {
        AgentFrameReader reader;
        AgentCodecError error = AgentCodecError::None;
        ASSERT_TRUE(reader.Append(item.bytes, error)) << item.what;
        AgentFrame frame;
        const AgentDecodeResult result = reader.Next(frame, AgentDirection::Request);
        EXPECT_EQ(result.outcome, AgentDecodeOutcome::Refused) << item.what;
        EXPECT_EQ(result.error, item.expected) << item.what;
    }
}

TEST(WebUiAgentProtocol, RefusesTrailingBytesAfterTheStrings) {
    std::string bytes = FrameBytes(1, static_cast<uint16_t>(AgentOp::OpenForRead), 0, {0}, {std::string("p")});
    bytes.append(3, '\0');
    // The prefix still describes the frame without the three bytes, so the payload itself is three longer than
    // its own counts account for. Rewrite the prefix to include them.
    const uint32_t payload = static_cast<uint32_t>(bytes.size()) - 4;
    for (int shift = 0; shift < 32; shift += 8)
        bytes[static_cast<size_t>(shift / 8)] = static_cast<char>((payload >> shift) & 0xFF);
    AgentFrameReader reader;
    AgentCodecError error = AgentCodecError::None;
    ASSERT_TRUE(reader.Append(bytes, error));
    AgentFrame frame;
    const AgentDecodeResult result = reader.Next(frame, AgentDirection::Request);
    EXPECT_EQ(result.outcome, AgentDecodeOutcome::Refused);
    EXPECT_EQ(result.error, AgentCodecError::TrailingBytes);
}

TEST(WebUiAgentProtocol, ReadsFramesThatArriveInPieces) {
    AgentFrame request;
    request.request_id = 5;
    request.op = AgentOp::ListFolder;
    request.fields = {0, 50};
    request.strings = {"C:\\videos"};
    std::string bytes;
    ASSERT_TRUE(Encode(request, AgentDirection::Request, bytes));

    AgentFrameReader reader;
    AgentFrame decoded;
    AgentCodecError error = AgentCodecError::None;
    size_t offset = 0;
    AgentDecodeResult result;
    while (offset < bytes.size()) {
        const size_t step = std::min<size_t>(3, bytes.size() - offset);
        ASSERT_TRUE(reader.Append(std::string_view(bytes).substr(offset, step), error));
        offset += step;
        result = reader.Next(decoded, AgentDirection::Request);
        if (result.outcome == AgentDecodeOutcome::Frame)
            break;
        EXPECT_EQ(result.outcome, AgentDecodeOutcome::MoreNeeded);
    }
    ASSERT_EQ(result.outcome, AgentDecodeOutcome::Frame);
    EXPECT_EQ(decoded.request_id, 5u);
    EXPECT_EQ(decoded.fields, request.fields);
    EXPECT_EQ(decoded.strings, request.strings);
}

TEST(WebUiAgentProtocol, StringBoundsComeFromTheOpTable) {
    // A cancelled folder picker is the one reply whose string may be empty.
    AgentFrame cancelled;
    cancelled.op = AgentOp::PickFolder;
    cancelled.strings = {std::string()};
    AgentCodecError error = AgentCodecError::None;
    EXPECT_TRUE(ce::frontend::agent::ValidateAgentFrameShape(cancelled, AgentDirection::Response, error))
        << ce::frontend::agent::AgentCodecErrorName(error);

    // A failed reply without its sentence leaves the page nothing to print, so it is not a reply. Its field list is
    // already empty here, because a failed reply may carry no fields either and the field rule is checked first.
    AgentFrame silent;
    silent.op = AgentOp::OpenForRead;
    silent.status = AgentStatus::Refused;
    EXPECT_FALSE(ce::frontend::agent::ValidateAgentFrameShape(silent, AgentDirection::Response, error));
    EXPECT_EQ(error, AgentCodecError::StringCount);

    // A refusal for open_for_read, whose Ok reply promises two fields: the one sentence is the whole frame.
    AgentFrame refusal = ce::frontend::agent::MakeAgentRefusal(ce::frontend::agent::HeaderOf(1, 1, 0),
                                                               AgentStatus::Refused, "no");
    EXPECT_TRUE(ce::frontend::agent::ValidateAgentFrameShape(refusal, AgentDirection::Response, error))
        << ce::frontend::agent::AgentCodecErrorName(error);

    // The other half of the same rule: an Ok reply still has to carry what its op promises, so one field where this
    // op's reply row says two is not a reply either.
    AgentFrame hollow;
    hollow.op = AgentOp::OpenForRead;
    hollow.fields = {0};
    hollow.strings = {"C:/v/a.mp4"};
    EXPECT_FALSE(ce::frontend::agent::ValidateAgentFrameShape(hollow, AgentDirection::Response, error));
    EXPECT_EQ(error, AgentCodecError::FieldCount);
}

TEST(WebUiAgentProtocol, EveryRefusalEncodesWhateverTheOpsReplyShapeSays) {
    // Eight of the twelve ops promise two to five fields in their Ok reply. A refusal did none of that work, so it
    // carries none of those fields and still has to reach the tray: the reply shape follows the status, not the op.
    AgentCodecError error = AgentCodecError::None;
    for (const AgentOp op : AllOps()) {
        const auto* spec = ce::frontend::agent::FindAgentOpSpec(op);
        ASSERT_NE(spec, nullptr);
        const AgentFrame refusal = ce::frontend::agent::MakeAgentRefusal(
            ce::frontend::agent::HeaderOf(23, static_cast<uint16_t>(op), 0), AgentStatus::Refused, "no");
        ASSERT_TRUE(ce::frontend::agent::ValidateAgentFrameShape(refusal, AgentDirection::Response, error))
            << spec->name << ": " << ce::frontend::agent::AgentCodecErrorName(error);
        std::string bytes;
        ASSERT_TRUE(Encode(refusal, AgentDirection::Response, bytes)) << spec->name;
        const std::vector<AgentFrame> frames = DecodeAll(bytes, AgentDirection::Response, error);
        ASSERT_EQ(frames.size(), 1u) << spec->name;
        EXPECT_EQ(error, AgentCodecError::None) << spec->name;
        EXPECT_EQ(frames[0].status, AgentStatus::Refused) << spec->name;
        EXPECT_TRUE(frames[0].fields.empty()) << spec->name;
        EXPECT_EQ(frames[0].strings, (std::vector<std::string>{"no"})) << spec->name;
    }
    // A failed reply may carry an optional refusal code in field 0, and refuses two fields.
    const AgentFrame coded = ce::frontend::agent::MakeAgentRefusal(
        ce::frontend::agent::HeaderOf(26, static_cast<uint16_t>(AgentOp::MediaSegment), 0), AgentStatus::Refused,
        "too large", ce::frontend::agent::AgentRefusalCode::SegmentTooLarge);
    ASSERT_EQ(coded.fields.size(), 1u);
    EXPECT_EQ(ce::frontend::agent::AgentRefusalCodeOf(coded), ce::frontend::agent::AgentRefusalCode::SegmentTooLarge);
    std::string coded_bytes;
    ASSERT_TRUE(Encode(coded, AgentDirection::Response, coded_bytes));
    const std::vector<AgentFrame> decoded = DecodeAll(coded_bytes, AgentDirection::Response, error);
    ASSERT_EQ(decoded.size(), 1u);
    EXPECT_EQ(error, AgentCodecError::None);
    EXPECT_EQ(ce::frontend::agent::AgentRefusalCodeOf(decoded[0]),
              ce::frontend::agent::AgentRefusalCode::SegmentTooLarge);
    EXPECT_EQ(decoded[0].strings, (std::vector<std::string>{"too large"}));

    AgentFrame two_fields = coded;
    two_fields.fields.push_back(2);
    EXPECT_FALSE(ce::frontend::agent::ValidateAgentFrameShape(two_fields, AgentDirection::Response, error));
    EXPECT_EQ(error, AgentCodecError::FieldCount);

    // An op the table does not carry is answered under the hello envelope, so even that refusal encodes - which is
    // what lets a session answer a hostile frame instead of ending over it.
    const AgentFrame unknown = ce::frontend::agent::MakeAgentRefusal(
        ce::frontend::agent::HeaderOf(24, 9999, 0), AgentStatus::Refused, "unknown_op");
    std::string bytes;
    ASSERT_TRUE(Encode(unknown, AgentDirection::Response, bytes));
}

TEST(WebUiAgentProtocol, ALongSentenceIsCutOnACharacterBoundary) {
    // A sentence over the bound is shortened, never split: half a multi-byte character would be invalid UTF-8, and
    // the refusal carrying it would then fail its own check instead of reaching the page.
    std::string message(kMaxSentenceBytes - 1, 'a');
    message.append("\xC3\xA9");  // one two-byte character, straddling the cut
    const AgentFrame refusal = ce::frontend::agent::MakeAgentRefusal(
        ce::frontend::agent::HeaderOf(25, static_cast<uint16_t>(AgentOp::OpenForRead), 0), AgentStatus::Refused,
        message);
    ASSERT_EQ(refusal.strings.size(), 1u);
    EXPECT_EQ(refusal.strings[0], std::string(kMaxSentenceBytes - 1, 'a'));
    std::string bytes;
    EXPECT_TRUE(Encode(refusal, AgentDirection::Response, bytes));
}

TEST(WebUiAgentProtocol, PinsTheFieldArrayAndTwoStringsByteForByte) {
    // The envelope pin above fixes the twenty bytes every frame starts with. This one fixes what follows them, since
    // a frame with one field and two strings has no op whose shape admits it: the fields are a little-endian i64
    // each, in order, and the strings are length-prefixed and concatenated with nothing between them.
    AgentFrame reply;
    reply.request_id = 0x01020304;
    reply.op = AgentOp::MediaSegment;
    reply.status = AgentStatus::Ok;
    reply.fields = {0x0102030405060708LL, -1};
    reply.strings = {"seg", "C:/v/a.mp4"};
    std::string encoded;
    ASSERT_TRUE(Encode(reply, AgentDirection::Response, encoded));

    const std::string expected =
        std::string("\x31\x00\x00\x00"                     // payload length 49
                    "\x04\x03\x02\x01"                     // request id 0x01020304
                    "\x0A\x00"                             // op 10 = media_segment
                    "\x00\x00"                             // status 0 = ok
                    "\x02\x00"                             // two fields
                    "\x02\x00"                             // two strings
                    "\x08\x07\x06\x05\x04\x03\x02\x01"     // field 0 = 0x0102030405060708
                    "\xFF\xFF\xFF\xFF\xFF\xFF\xFF\xFF"     // field 1 = -1, sign and all
                    "\x03\x00\x00\x00",                    // the first string's length
                    36) +
        "seg" + std::string("\x0A\x00\x00\x00", 4) + "C:/v/a.mp4";
    EXPECT_EQ(encoded, expected);

    AgentCodecError error = AgentCodecError::None;
    const std::vector<AgentFrame> frames = DecodeAll(encoded, AgentDirection::Response, error);
    ASSERT_EQ(frames.size(), 1u);
    EXPECT_EQ(error, AgentCodecError::None);
    EXPECT_EQ(frames[0].fields, reply.fields);
    EXPECT_EQ(frames[0].strings, reply.strings);
}

TEST(WebUiAgentProtocol, ReadsAReplyLiteralThisBuildDidNotWrite) {
    // Bytes written out by hand rather than produced here: a hello refusal carrying its sentence. It pins the reply
    // direction, and it pins the shape every refusal has - no fields - which is how an op whose Ok reply needs five
    // of them still refuses.
    const std::string bytes =
        std::string("\x15\x00\x00\x00"    // payload length 21
                    "\x00\x00\x00\x00"    // request id 0
                    "\x00\x00"            // op 0 = hello
                    "\x02\x00"            // status 2 = refused
                    "\x00\x00"            // no fields
                    "\x01\x00"            // one string
                    "\x05\x00\x00\x00",   // its length
                    20) +
        "nonce";
    AgentFrameReader reader;
    AgentCodecError error = AgentCodecError::None;
    ASSERT_TRUE(reader.Append(bytes, error));
    AgentFrame frame;
    const AgentDecodeResult result = reader.Next(frame, AgentDirection::Response);
    ASSERT_EQ(result.outcome, AgentDecodeOutcome::Frame);
    EXPECT_EQ(frame.request_id, 0u);
    EXPECT_EQ(frame.op, AgentOp::Hello);
    EXPECT_EQ(frame.status, AgentStatus::Refused);
    EXPECT_TRUE(frame.fields.empty());
    EXPECT_EQ(frame.strings, (std::vector<std::string>{"nonce"}));
    // Canonical: encoding what was read reproduces the literal, byte for byte.
    std::string again;
    ASSERT_TRUE(Encode(frame, AgentDirection::Response, again));
    EXPECT_EQ(again, bytes);
}

TEST(WebUiAgentProtocol, TheCapsMatchTheDocumentedEnvelope) {
    EXPECT_EQ(kMaxFields, 8u);
    EXPECT_EQ(kMaxStrings, 256u);
    EXPECT_EQ(kMaxPayloadBytes, 4u * 1024u * 1024u);
    // Every op's declared counts stay inside the frame caps, so no table entry can describe a frame the reader
    // would refuse for its counts alone.
    for (const AgentOp op : AllOps()) {
        const auto* spec = ce::frontend::agent::FindAgentOpSpec(op);
        ASSERT_NE(spec, nullptr);
        for (const AgentDirection direction : {AgentDirection::Request, AgentDirection::Response}) {
            const auto& shape = ce::frontend::agent::AgentShapeFor(*spec, direction);
            EXPECT_LE(shape.max_fields, kMaxFields) << spec->name;
            EXPECT_LE(shape.max_strings, kMaxStrings) << spec->name;
            EXPECT_LE(shape.min_fields, shape.max_fields) << spec->name;
            EXPECT_LE(shape.min_strings, shape.max_strings) << spec->name;
            EXPECT_LE(shape.min_string_bytes, shape.max_string_bytes) << spec->name;
        }
    }
}

}  // namespace
