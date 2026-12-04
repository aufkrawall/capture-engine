// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "frontend/webui/webui_request_gate.h"

#include "frontend/webui/webui_auth.h"

namespace ce::frontend::webui {

const char* GateRejectionName(GateRejection rejection) {
    switch (rejection) {
        case GateRejection::None:
            return "none";
        case GateRejection::Method:
            return "method";
        case GateRejection::Host:
            return "host";
        case GateRejection::Origin:
            return "origin";
        case GateRejection::Cookie:
            return "cookie";
        case GateRejection::Csrf:
            return "csrf";
        case GateRejection::Duplicate:
            return "duplicate";
    }
    return "unknown";
}

bool IsKnownMethod(std::string_view method) {
    // OPTIONS and CONNECT are absent on purpose: the only client is a same-origin page, so there is no
    // preflight to answer, and a proxy-style method has no business on this socket.
    return method == "GET" || method == "HEAD" || method == "POST" || method == "PUT" || method == "DELETE";
}

bool IsMutatingMethod(std::string_view method) {
    return method == "POST" || method == "PUT" || method == "DELETE";
}

GateRejection EvaluateRequestGate(const GateInput& input, const GateConfig& config) {
    if (!IsKnownMethod(input.method))
        return GateRejection::Method;
    // Host is compared verbatim: a page on another origin sends its own name here, which is what a
    // DNS-rebinding attack relies on.
    if (input.host.empty() || !ConstantTimeEquals(input.host, config.expected_host))
        return GateRejection::Host;
    // Same-origin GETs may omit Origin; a cross-site one never does.
    if (!input.origin.empty() && !ConstantTimeEquals(input.origin, config.expected_origin))
        return GateRejection::Origin;
    if (!config.require_cookie)
        return GateRejection::None;
    const std::string_view presented = ParseCookieValue(input.cookie, config.cookie_name);
    if (presented.empty() || !ConstantTimeEquals(presented, config.cookie_value))
        return GateRejection::Cookie;
    if (config.require_csrf && IsMutatingMethod(input.method)) {
        if (input.csrf.empty() || !ConstantTimeEquals(input.csrf, config.csrf_token))
            return GateRejection::Csrf;
    }
    return GateRejection::None;
}

}  // namespace ce::frontend::webui
