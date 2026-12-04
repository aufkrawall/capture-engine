// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The request gate every request passes through (llm-wiki/webui.md, invariant 5.3). The bootstrap link is how a tab
// gets its cookie, so it is checked with `require_cookie = false`: Host and Origin still apply to it.
//
// The server is reachable from any process on the machine, and a browser tab can be pointed at it by a web
// page, so a request is admitted only when all of these hold:
//   * `Host` is exactly `127.0.0.1:<port>` - a DNS-rebinding page sends its own name here;
//   * `Origin`, if present, is exactly `http://127.0.0.1:<port>` - a cross-site form/fetch sends its own;
//   * the path-scoped session cookie matches the live session (constant time);
//   * a mutating method also echoes the CSRF token from `GET .../api/v1/session`.
// The gate is socket-free and clock-free so every rejection has a unit test; the server turns the decision
// into a status and a log line and nothing else.

#include <cstdint>
#include <string>
#include <string_view>

namespace ce::frontend::webui {

struct GateConfig {
    std::string expected_host;    // "127.0.0.1:48713", compared verbatim
    std::string expected_origin;  // "http://127.0.0.1:48713", compared verbatim
    std::string cookie_name = "ce_sid";
    std::string cookie_value;
    std::string csrf_header = "X-CE-CSRF";
    std::string csrf_token;
    bool require_csrf = true;
    // False only for the bootstrap link: it hands out the cookie, so it cannot ask for one (and it is GET-only).
    bool require_cookie = true;
};

struct GateInput {
    std::string_view method;
    std::string_view host;
    std::string_view origin;
    std::string_view cookie;  // the whole Cookie header, or empty
    std::string_view csrf;    // the CSRF header value, or empty
};

// Why a request was refused. `None` admits it. The values are stable so the log lines stay greppable.
enum class GateRejection {
    None,
    Method,     // not one of GET/HEAD/POST/PUT/DELETE
    Host,       // missing or not exactly the loopback host
    Origin,     // present and not exactly the loopback origin
    Cookie,     // missing or wrong
    Csrf,       // missing or wrong on a mutating request
    Duplicate,  // more than one Host, Origin or CSRF header
};

const char* GateRejectionName(GateRejection rejection);
GateRejection EvaluateRequestGate(const GateInput& input, const GateConfig& config);
bool IsMutatingMethod(std::string_view method);
bool IsKnownMethod(std::string_view method);

}  // namespace ce::frontend::webui
