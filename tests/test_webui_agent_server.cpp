// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
// The agent's serving loop (llm-wiki/webui.md, slice 1C): the hello handshake, the answer every unimplemented op
// gets, and the two rules that end the process. Everything runs over an in-memory channel with an injected parent
// probe, so a session that should stop on a parent exit is proven to stop without a pipe, a thread or a sleep.
#include "frontend/agent/agent_link.h"
#include "frontend/agent/agent_server.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using ce::frontend::agent::AgentChannel;
using ce::frontend::agent::AgentCodecError;
using ce::frontend::agent::AgentDirection;
using ce::frontend::agent::AgentFrame;
using ce::frontend::agent::AgentFrameReader;
using ce::frontend::agent::AgentOp;
using ce::frontend::agent::AgentService;
using ce::frontend::agent::AgentSession;
using ce::frontend::agent::AgentSessionEnd;
using ce::frontend::agent::AgentSessionOptions;
using ce::frontend::agent::AgentStatus;
using ce::frontend::agent::AgentWait;
using ce::frontend::agent::FakeAgent;
using ce::frontend::agent::MakeParentExitProbe;
using ce::frontend::agent::NoAgentLink;

const std::string kNonce(32, 'c');

// The agent's transport, in memory. `on_empty` runs when the loop asks for input the tray has not sent: a test
// uses it to end the session (by ending the parent) at a defined point instead of after a duration.
class MemoryAgentChannel final : public AgentChannel {
public:
    void Queue(const std::string& bytes) { incoming_.append(bytes); }
    void QueueFrame(const AgentFrame& frame, AgentDirection direction) {
        std::string bytes;
        AgentCodecError error = AgentCodecError::None;
        EXPECT_TRUE(ce::frontend::agent::EncodeAgentFrame(frame, direction, bytes, error))
            << ce::frontend::agent::AgentCodecErrorName(error);
        incoming_.append(bytes);
    }
    void CloseTrayEnd() { closed_ = true; }
    std::function<void()> on_empty;

    AgentWait Wait(int64_t) override {
        if (!incoming_.empty())
            return AgentWait::Readable;
        if (closed_)
            return AgentWait::Closed;
        if (on_empty)
            on_empty();
        return AgentWait::Timeout;
    }
    bool ReadAvailable(std::string& out, std::string& error) override {
        if (incoming_.empty()) {
            error = "the tray closed the pipe";
            return false;
        }
        out.append(incoming_);
        incoming_.clear();
        return true;
    }
    bool Write(std::string_view bytes, std::string&) override {
        outgoing_.append(bytes);
        return true;
    }

    const std::string& outgoing() const { return outgoing_; }

private:
    std::string incoming_;
    std::string outgoing_;
    bool closed_ = false;
};

AgentFrame TrayHelloVerdict() {
    AgentFrame verdict;
    verdict.request_id = 0;
    verdict.op = AgentOp::Hello;
    verdict.status = AgentStatus::Ok;
    return verdict;
}

AgentFrame Request(AgentOp op, uint32_t request_id) {
    return ce::frontend::agent::MakeAgentRequest(op, request_id);
}

// Pulls the frames the agent wrote, one expected direction each, in the order the session produced them.
std::vector<AgentFrame> DecodeOutgoing(const std::string& bytes, const std::vector<AgentDirection>& directions) {
    std::vector<AgentFrame> frames;
    AgentFrameReader reader;
    AgentCodecError error = AgentCodecError::None;
    if (!reader.Append(bytes, error))
        return frames;
    for (const AgentDirection direction : directions) {
        AgentFrame frame;
        const auto result = reader.Next(frame, direction);
        if (result.outcome != ce::frontend::agent::AgentDecodeOutcome::Frame)
            break;
        frames.push_back(frame);
    }
    return frames;
}

// A frame the codec refuses because its op is not in the table: the one thing the encoder will not produce.
std::string UnknownOpFrame() {
    std::string bytes;
    const auto push16 = [&bytes](uint16_t value) {
        bytes.push_back(static_cast<char>(value & 0xFF));
        bytes.push_back(static_cast<char>((value >> 8) & 0xFF));
    };
    const auto push32 = [&bytes](uint32_t value) {
        for (int shift = 0; shift < 32; shift += 8)
            bytes.push_back(static_cast<char>((value >> shift) & 0xFF));
    };
    push32(12 + 4 + 4);  // the twelve header bytes, one string length and its four bytes
    push32(77);   // request id
    push16(9999); // an op no build has
    push16(0);
    push16(0);
    push16(0);
    push32(4);    // one string of four bytes, so the frame is well formed apart from its op
    bytes.append("path");
    return bytes;
}

TEST(WebUiAgentSession, HandshakesThenServesUntilTheParentEnds) {
    MemoryAgentChannel channel;
    AgentService service;
    bool parent_exited = false;
    AgentSessionOptions options;
    options.nonce_hex = kNonce;
    options.parent_exited = [&parent_exited] { return parent_exited; };
    AgentSession session(service, options);

    channel.QueueFrame(TrayHelloVerdict(), AgentDirection::Response);
    AgentFrame request = Request(AgentOp::OpenForRead, 3);
    request.fields = {0};
    request.strings = {"C:\\videos\\a.mp4"};
    channel.QueueFrame(request, AgentDirection::Request);
    // Once the queued work is answered, the parent ends: the loop must notice it instead of waiting forever.
    channel.on_empty = [&parent_exited] { parent_exited = true; };

    EXPECT_EQ(session.Run(channel), AgentSessionEnd::ParentExited);
    EXPECT_FALSE(session.last_error().empty());

    const std::vector<AgentFrame> frames =
        DecodeOutgoing(channel.outgoing(), {AgentDirection::Request, AgentDirection::Response});
    ASSERT_EQ(frames.size(), 2u);
    EXPECT_EQ(frames[0].op, AgentOp::Hello);
    ASSERT_EQ(frames[0].strings.size(), 1u);
    EXPECT_EQ(frames[0].strings[0], kNonce);
    EXPECT_EQ(frames[1].request_id, 3u);
    EXPECT_EQ(frames[1].op, AgentOp::OpenForRead);
    EXPECT_EQ(frames[1].status, AgentStatus::NotImplementedInThisBuild);
    // A reply that is not Ok is its sentence and no fields, even though this op's Ok reply promises two.
    EXPECT_TRUE(frames[1].fields.empty());
    ASSERT_EQ(frames[1].strings.size(), 1u);
    EXPECT_EQ(frames[1].strings[0],
              ce::frontend::agent::FindAgentOpSpec(AgentOp::OpenForRead)->pending_sentence);
}

TEST(WebUiAgentSession, EndsWhenTheTrayClosesThePipe) {
    MemoryAgentChannel channel;
    AgentService service;
    AgentSessionOptions options;
    options.nonce_hex = kNonce;
    AgentSession session(service, options);
    channel.QueueFrame(TrayHelloVerdict(), AgentDirection::Response);
    channel.CloseTrayEnd();
    EXPECT_EQ(session.Run(channel), AgentSessionEnd::TrayClosed);
}

TEST(WebUiAgentSession, EndsWhenTheTrayRefusesTheHandshake) {
    MemoryAgentChannel channel;
    AgentService service;
    AgentSessionOptions options;
    options.nonce_hex = kNonce;
    AgentSession session(service, options);
    AgentFrame refusal;
    refusal.op = AgentOp::Hello;
    refusal.status = AgentStatus::Refused;
    refusal.strings = {"nonce mismatch"};
    channel.QueueFrame(refusal, AgentDirection::Response);
    channel.CloseTrayEnd();
    EXPECT_EQ(session.Run(channel), AgentSessionEnd::HandshakeRefused);
    EXPECT_EQ(session.last_error(), "nonce mismatch");
}

TEST(WebUiAgentSession, RefusesAnUnknownOpAndKeepsServing) {
    MemoryAgentChannel channel;
    AgentService service;
    bool parent_exited = false;
    AgentSessionOptions options;
    options.nonce_hex = kNonce;
    options.parent_exited = [&parent_exited] { return parent_exited; };
    AgentSession session(service, options);
    channel.QueueFrame(TrayHelloVerdict(), AgentDirection::Response);
    channel.Queue(UnknownOpFrame());
    // A request the codec can encode: reveal takes one path and no fields. Building a bare MakeAgentRequest here would
    // be a frame no op's row admits, which is a codec test, not this one - the point is what the session does with the
    // request that follows the refused one.
    AgentFrame reveal = Request(AgentOp::Reveal, 4);
    reveal.strings.push_back("C:\\videos\\a.mp4");
    channel.QueueFrame(reveal, AgentDirection::Request);
    channel.on_empty = [&parent_exited] { parent_exited = true; };

    EXPECT_EQ(session.Run(channel), AgentSessionEnd::ParentExited);
    const std::vector<AgentFrame> frames = DecodeOutgoing(
        channel.outgoing(), {AgentDirection::Request, AgentDirection::Response, AgentDirection::Response});
    ASSERT_EQ(frames.size(), 3u);
    EXPECT_EQ(frames[1].status, AgentStatus::Refused);
    EXPECT_TRUE(frames[1].fields.empty());
    ASSERT_EQ(frames[1].strings.size(), 1u);
    EXPECT_EQ(frames[1].strings[0], "unknown_op");
    // The session kept serving: the op behind the refused frame was answered, with its own sentence rather than a
    // dropped pipe.
    EXPECT_EQ(frames[2].request_id, 4u);
    EXPECT_EQ(frames[2].status, AgentStatus::NotImplementedInThisBuild);
    ASSERT_EQ(frames[2].strings.size(), 1u);
    EXPECT_EQ(frames[2].strings[0],
              ce::frontend::agent::FindAgentOpSpec(AgentOp::Reveal)->pending_sentence);
}

TEST(WebUiAgentSession, AnswersEveryOpThisBuildCannotPerform) {
    MemoryAgentChannel channel;
    AgentService service;
    AgentSessionOptions options;
    options.nonce_hex = kNonce;
    AgentSession session(service, options);
    channel.QueueFrame(TrayHelloVerdict(), AgentDirection::Response);
    // Every op in the table, hello included: no handler is installed, so each request must be answered with its own
    // sentence rather than ending the session on a reply that could not be encoded.
    std::vector<AgentOp> ops;
    for (uint16_t code = 0; ce::frontend::agent::FindAgentOpSpec(code) != nullptr; ++code)
        ops.push_back(static_cast<AgentOp>(code));
    ASSERT_EQ(ops.size(), 15u);
    uint32_t request_id = 100;
    for (const AgentOp op : ops) {
        const auto* spec = ce::frontend::agent::FindAgentOpSpec(op);
        ASSERT_NE(spec, nullptr);
        AgentFrame request = Request(op, request_id++);
        for (uint16_t index = 0; index < spec->request.min_fields; ++index)
            request.fields.push_back(index);
        for (uint16_t index = 0; index < spec->request.min_strings; ++index)
            request.strings.emplace_back(std::max<size_t>(spec->request.min_string_bytes, 1), 'q');
        channel.QueueFrame(request, AgentDirection::Request);
    }
    channel.CloseTrayEnd();

    EXPECT_EQ(session.Run(channel), AgentSessionEnd::TrayClosed);
    std::vector<AgentDirection> directions{AgentDirection::Request};
    directions.insert(directions.end(), ops.size(), AgentDirection::Response);
    const std::vector<AgentFrame> frames = DecodeOutgoing(channel.outgoing(), directions);
    ASSERT_EQ(frames.size(), ops.size() + 1);
    std::vector<std::string> sentences;
    for (size_t index = 0; index < ops.size(); ++index) {
        const AgentFrame& reply = frames[index + 1];
        const auto* spec = ce::frontend::agent::FindAgentOpSpec(ops[index]);
        ASSERT_NE(spec, nullptr);
        // NotImplementedInThisBuild is its own status, not a refusal: the page can say "could not read this file"
        // instead of guessing at a failure, and the log names the op.
        EXPECT_EQ(reply.status, AgentStatus::NotImplementedInThisBuild) << spec->name;
        EXPECT_EQ(reply.op, ops[index]) << spec->name;
        // The sentence and nothing else: the field counts this op's Ok reply promises play no part in a failure.
        EXPECT_TRUE(reply.fields.empty()) << spec->name;
        ASSERT_EQ(reply.strings.size(), 1u) << spec->name;
        EXPECT_EQ(reply.strings[0], spec->pending_sentence) << spec->name;
        EXPECT_NE(reply.strings[0].find("not implemented in this build"), std::string::npos) << spec->name;
        sentences.push_back(reply.strings[0]);
    }
    // Every op words its own answer: one sentence copied everywhere would hide which body is missing.
    for (size_t left = 0; left < sentences.size(); ++left) {
        for (size_t right = left + 1; right < sentences.size(); ++right)
            EXPECT_NE(sentences[left], sentences[right])
                << ce::frontend::agent::AgentOpName(static_cast<uint16_t>(ops[left])) << " and "
                << ce::frontend::agent::AgentOpName(static_cast<uint16_t>(ops[right]));
    }
}

TEST(WebUiAgentSession, AnInstalledHandlerReplacesTheDefault) {
    MemoryAgentChannel channel;
    AgentService service;
    service.SetHandler(AgentOp::ProbeMedia, [](const AgentFrame& request) {
        AgentFrame reply;
        reply.request_id = request.request_id;
        reply.op = request.op;
        reply.status = AgentStatus::Ok;
        reply.fields = {1500, 1920, 1080, 1, 1, 1};
        reply.strings = {request.strings.front(), "mp4", "0|aac|2|48000|und|"};
        return reply;
    });
    EXPECT_TRUE(service.implemented(AgentOp::ProbeMedia));
    EXPECT_FALSE(service.implemented(AgentOp::Launch));

    AgentSessionOptions options;
    options.nonce_hex = kNonce;
    AgentSession session(service, options);
    channel.QueueFrame(TrayHelloVerdict(), AgentDirection::Response);
    AgentFrame request = Request(AgentOp::ProbeMedia, 8);
    request.strings = {"C:\\videos\\a.mp4"};
    channel.QueueFrame(request, AgentDirection::Request);
    channel.CloseTrayEnd();
    EXPECT_EQ(session.Run(channel), AgentSessionEnd::TrayClosed);

    const std::vector<AgentFrame> frames =
        DecodeOutgoing(channel.outgoing(), {AgentDirection::Request, AgentDirection::Response});
    ASSERT_EQ(frames.size(), 2u);
    EXPECT_EQ(frames[1].status, AgentStatus::Ok);
    EXPECT_EQ(frames[1].fields, (std::vector<int64_t>{1500, 1920, 1080, 1, 1, 1}));
    EXPECT_EQ(frames[1].strings,
              (std::vector<std::string>{"C:\\videos\\a.mp4", "mp4", "0|aac|2|48000|und|"}));
}

TEST(WebUiAgentSession, AParentThatAlreadyEndedIsNotServed) {
    MemoryAgentChannel channel;
    AgentService service;
    AgentSessionOptions options;
    options.nonce_hex = kNonce;
    options.parent_exited = [] { return true; };
    AgentSession session(service, options);
    EXPECT_EQ(session.Run(channel), AgentSessionEnd::ParentExited);
    EXPECT_TRUE(channel.outgoing().empty());  // not even the hello frame was sent
}

TEST(WebUiAgentSession, TheParentProbeFollowsTheProcessHandle) {
    HANDLE ended = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ASSERT_NE(ended, nullptr);
    const auto probe = MakeParentExitProbe(ended);
    ASSERT_TRUE(static_cast<bool>(probe));
    EXPECT_FALSE(probe());
    SetEvent(ended);
    EXPECT_TRUE(probe());
    CloseHandle(ended);
    // No handle means no rule: the tray's job object is what ends the agent in that case.
    EXPECT_FALSE(static_cast<bool>(MakeParentExitProbe(nullptr)));
}

TEST(WebUiAgentLink, TheFakeAgentAnswersByOpAndFallsBackToThePendingAnswer) {
    FakeAgent agent;
    agent.Succeed(AgentOp::Reveal, {}, {"C:\\videos"});
    EXPECT_EQ(agent.Call(Request(AgentOp::Reveal, 1)).status, AgentStatus::Ok);
    const AgentFrame pending = agent.Call(Request(AgentOp::Launch, 2));
    EXPECT_EQ(pending.status, AgentStatus::NotImplementedInThisBuild);
    EXPECT_EQ(pending.request_id, 2u);
    EXPECT_EQ(agent.requests().size(), 2u);
    EXPECT_EQ(agent.call_count(AgentOp::Reveal), 1u);

    agent.Refuse(AgentOp::Launch, AgentStatus::Refused, "the run box is not allowed");
    const AgentFrame refused = agent.Call(Request(AgentOp::Launch, 3));
    EXPECT_EQ(refused.status, AgentStatus::Refused);
    EXPECT_EQ(refused.strings.at(0), "the run box is not allowed");
}

TEST(WebUiAgentLink, NoAgentLinkSaysTheAgentIsNotRunning) {
    NoAgentLink link;
    const AgentFrame reply = link.Call(Request(AgentOp::OpenForRead, 5));
    EXPECT_EQ(reply.status, AgentStatus::Unavailable);
    EXPECT_EQ(reply.request_id, 5u);
    ASSERT_EQ(reply.strings.size(), 1u);
    EXPECT_EQ(reply.strings[0], "The desktop-user agent is not running.");
}

}  // namespace
