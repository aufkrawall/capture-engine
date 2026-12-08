// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The web UI's cache folders (llm-wiki/webui-agent.md): one place that names them, because two processes must agree on
// each. The desktop-user agent writes a derived file into one of them - a thumbnail, a media segment - and the tray reads
// it back after proving the file it was told about lies inside the folder it computes itself
// (frontend/webui/webui_agent_cache_file.h). A second spelling of a folder name on either side would make that proof
// refuse every real file, or - worse - pass for the wrong folder.
//
// Each folder is `%LOCALAPPDATA%\CaptureEngine\webui_cache\<leaf>` for the account the calling process runs as. The agent
// runs as the desktop user; the tray normally runs as the same person (elevated or not), so both name one folder. A tray
// that runs as another account (over-the-shoulder elevation) names another folder and refuses to serve files from one it
// does not own, which is a failure the page words rather than a read the tray should not make.

#include <string>
#include <string_view>

namespace ce::frontend::agent {

// `%LOCALAPPDATA%\CaptureEngine\webui_cache\<leaf>` for this process's own account, or empty when LOCALAPPDATA cannot be
// named. Nothing is created: the writer creates its folder on first use, and a reader has nothing to create.
std::wstring DefaultWebUiCacheFolder(std::wstring_view leaf);

// The media segmenter's folder (agent_media_segment.h), `...\webui_cache\segments`.
std::wstring DefaultSegmentCacheRoot();

}  // namespace ce::frontend::agent
