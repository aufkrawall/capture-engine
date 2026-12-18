// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The Audio page's list of sound devices, live:
//
//   GET  /api/v1/audio/levels   {"endpoints":[{"id":"{0.0.0...}","kind":"render","default":true,"communications":false,
//                                              "level":62},{"id":"{0.0.1...}","kind":"capture",...,"level":null}]}
//        Every connected device with how loud it is, 0 to 100; null for a microphone nobody records. The page asks
//        several times a second, so names and everything else that rarely changes stay with /api/v1/devices.
//        -> 503 {"error":"audio_unavailable"}   Windows did not answer
//   POST /api/v1/audio/listen   {"device":"{0.0.1...}"} records that microphone for "seconds", so the levels have a
//        number for it: {"listening":true,"seconds":15}. {"device":""} stops it: {"listening":false,"seconds":0}.
//        -> 400 {"error":"invalid_body"}         no "device" in the body
//        -> 404 {"error":"unknown_microphone"}   no connected microphone has that id
//        -> 403 {"error":"microphone_denied"}    Windows keeps apps from using microphones
//        -> 503 {"error":"microphone_failed"}    it could not be opened, for example because a program owns it alone

#include <string_view>

#include "frontend/webui/webui_http.h"
#include "frontend/webui/webui_runtime_facade.h"

namespace ce::frontend::webui {

class WebUiAudioRoutes {
public:
    explicit WebUiAudioRoutes(RuntimeFacade& runtime) : runtime_(runtime) {}

    // True when `path` is one of the two (with or without the leading '/'); the answer is then in `out`.
    bool Handle(const HttpRequest& request, std::string_view path, HttpResponse& out);

private:
    void WriteLevels(HttpResponse& out);
    void Listen(const HttpRequest& request, HttpResponse& out);

    RuntimeFacade& runtime_;
};

}  // namespace ce::frontend::webui
