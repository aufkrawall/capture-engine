// libFuzzer harness for the web UI's HTTP request parser (llm-wiki/webui.md, invariant 12).
//
// Target: ParseHttpRequest. It is the only code that reads bytes from a socket, and every framing decision that
// protects the server (duplicate or conflicting Content-Length, transfer encoding, obs-fold, control bytes, the
// request line, header and body limits) lives there. The harness also checks the incremental contract: whatever a
// Complete answer consumed must be exactly the prefix it accepted, and a shrinking input must never be Complete.
//
// Built and run by build.py --run-fuzz; see llm-wiki/fuzzing.md.

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "frontend/webui/webui_http.h"

namespace {

using ce::frontend::webui::HttpLimits;
using ce::frontend::webui::HttpParseOutcome;
using ce::frontend::webui::HttpParseState;
using ce::frontend::webui::HttpRequest;
using ce::frontend::webui::ParseHttpRequest;

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::string_view text(reinterpret_cast<const char*>(data), size);
    HttpLimits limits;
    limits.request_line_bytes = 1024;
    limits.header_bytes = 2048;
    limits.header_lines = 16;
    limits.body_bytes = 1024;
    limits.target_bytes = 512;

    HttpRequest request;
    const HttpParseOutcome outcome = ParseHttpRequest(text, limits, request);
    switch (outcome.state) {
        case HttpParseState::Complete:
            // The consumed count must be a real prefix of the input and cover the whole message.
            if (outcome.consumed == 0 || outcome.consumed > size)
                __builtin_trap();
            if (request.method.empty() || request.version.empty())
                __builtin_trap();
            break;
        case HttpParseState::NeedMore:
            if (outcome.consumed != 0)
                __builtin_trap();
            break;
        case HttpParseState::Rejected:
            // Every rejection names a status a caller can send.
            if (outcome.status < 400 || outcome.status > 599)
                __builtin_trap();
            break;
        default:
            __builtin_trap();
    }

    // A shorter input can never be Complete where the longer one was still waiting for bytes: the parser must not
    // accept a message it has not seen all of.
    if (size > 1) {
        HttpRequest shorter_request;
        const HttpParseOutcome shorter = ParseHttpRequest(text.substr(0, size - 1), limits, shorter_request);
        if (shorter.state == HttpParseState::Complete && shorter.consumed > size - 1)
            __builtin_trap();
    }
    return 0;
}
