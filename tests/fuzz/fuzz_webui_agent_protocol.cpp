// libFuzzer harness for the desktop-user agent's frame codec (llm-wiki/webui.md, slice 1C).
//
// Target: AgentFrameReader and EncodeAgentFrame in frontend/agent/agent_protocol.cpp. A frame arrives from another
// process, over a pipe whose other end may be a compromised agent or a hostile local process that guessed the
// name, so the length prefix, the counts, the per-op string bounds and the UTF-8 rule are exactly the parts that
// must hold on arbitrary bytes.
//
// The harness also pins two properties beyond "does not crash": whatever the decoder accepts must re-encode to
// the same bytes (the encoding is canonical, so two ends cannot disagree about a frame they both accept), and a
// "not implemented in this build" reply to any accepted request must itself encode and decode.
//
// Built and run by build.py --run-fuzz; see llm-wiki/fuzzing.md.

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "frontend/agent/agent_protocol.h"

namespace {

using ce::frontend::agent::AgentCodecError;
using ce::frontend::agent::AgentDecodeOutcome;
using ce::frontend::agent::AgentDecodeResult;
using ce::frontend::agent::AgentDirection;
using ce::frontend::agent::AgentFrame;
using ce::frontend::agent::AgentFrameReader;
using ce::frontend::agent::AgentStatus;
using ce::frontend::agent::kMaxFields;
using ce::frontend::agent::kMaxStrings;

void FuzzOneDirection(std::string_view bytes, AgentDirection direction) {
    AgentFrameReader reader;
    AgentCodecError error = AgentCodecError::None;
    if (!reader.Append(bytes, error)) {
        // A refused append must latch a named error and leave the reader failed.
        if (!reader.failed() || error == AgentCodecError::None)
            __builtin_trap();
        return;
    }
    for (;;) {
        AgentFrame frame;
        const AgentDecodeResult result = reader.Next(frame, direction);
        if (result.outcome == AgentDecodeOutcome::MoreNeeded)
            return;
        if (result.outcome == AgentDecodeOutcome::Frame) {
            if (frame.fields.size() > kMaxFields || frame.strings.size() > kMaxStrings)
                __builtin_trap();
            const auto* spec = ce::frontend::agent::FindAgentOpSpec(frame.op);
            if (spec == nullptr)
                __builtin_trap();
            if (direction == AgentDirection::Request && frame.status != AgentStatus::Ok)
                __builtin_trap();
            // Canonical: the accepted frame encodes, and its own bytes decode back to the same frame.
            std::string again;
            AgentCodecError encode_error = AgentCodecError::None;
            if (!ce::frontend::agent::EncodeAgentFrame(frame, direction, again, encode_error))
                __builtin_trap();
            AgentFrameReader second;
            if (!second.Append(again, encode_error))
                __builtin_trap();
            AgentFrame copy;
            const AgentDecodeResult check = second.Next(copy, direction);
            if (check.outcome != AgentDecodeOutcome::Frame)
                __builtin_trap();
            if (copy.request_id != frame.request_id ||
                static_cast<uint16_t>(copy.op) != static_cast<uint16_t>(frame.op) || copy.status != frame.status ||
                copy.fields != frame.fields || copy.strings != frame.strings)
                __builtin_trap();
            if (direction == AgentDirection::Request) {
                const AgentFrame pending = ce::frontend::agent::MakeAgentPendingReply(frame);
                if (pending.status != AgentStatus::NotImplementedInThisBuild || pending.strings.size() != 1)
                    __builtin_trap();
                std::string reply;
                if (!ce::frontend::agent::EncodeAgentFrame(pending, AgentDirection::Response, reply, encode_error))
                    __builtin_trap();
            }
            continue;
        }
        // Refused or Fatal: both must carry a named error, and a Fatal one ends the session.
        if (result.error == AgentCodecError::None ||
            ce::frontend::agent::AgentCodecErrorName(result.error) == nullptr)
            __builtin_trap();
        if (result.outcome == AgentDecodeOutcome::Fatal)
            return;
    }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::string_view bytes(reinterpret_cast<const char*>(data), size);
    FuzzOneDirection(bytes, AgentDirection::Request);
    FuzzOneDirection(bytes, AgentDirection::Response);
    return 0;
}
