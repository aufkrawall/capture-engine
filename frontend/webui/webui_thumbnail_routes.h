// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The one Library thumbnail route (llm-wiki/webui.md, plan slice 2 item 4; the contract is webui_thumbnail_api.h).
//
// The route owns three things and nothing else:
//   - asking the session's desktop-user agent for one picture (the `thumbnail` op), because reading a recording and
//     running the shell's thumbnail handler is user-path work and this process may be elevated (invariant 3);
//   - proving that the file the agent named is inside this process's own cache folder before opening it, so a reply
//     cannot talk this route into reading anything else - the agent is trusted, the path on the wire is still checked;
//   - answering the bytes with their type, a sane cache rule and the size the picture really has.
//
// The cache folder is the one the agent computes - `%LOCALAPPDATA%\CaptureEngine\webui_cache\thumbs` - and it is a
// constructor argument so a test can point it at a temporary directory. An empty argument selects the same default the
// agent uses, which is the ordinary case: the tray and the agent run as the same person, so both spellings name one
// folder. A tray that runs as another account (over-the-shoulder elevation) computes another folder and refuses to
// serve pictures from one it does not own, which is a 502 the page words rather than a read it should not make.

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

#include "frontend/agent/agent_protocol.h"
#include "frontend/webui/webui_http.h"
#include "frontend/webui/webui_runtime_facade.h"

namespace ce::frontend::webui {

class WebUiThumbnailRoutes {
public:
    using LogSink = std::function<void(int32_t, const std::string&)>;

    // `cache_root` empty selects DefaultThumbnailCacheRoot() at construction, as the agent does.
    explicit WebUiThumbnailRoutes(RuntimeFacade& runtime, std::wstring cache_root = {}, LogSink log = {});

    // True and `out` filled when `path` named this route's address, false when it did not.
    bool Handle(const HttpRequest& request, std::string_view path, HttpResponse& out);

private:
    void Serve(const HttpRequest& request, HttpResponse& out);
    // Asks the agent for one picture: true with the Ok reply in `reply`, false with the refusal already in `out`.
    bool AskAgent(std::string_view path, uint32_t width, uint32_t height, int64_t mtime, bool look_again,
                  agent::AgentFrame& reply, HttpResponse& out);

    RuntimeFacade& runtime_;
    std::wstring cache_root_;
    LogSink log_;
};

}  // namespace ce::frontend::webui
