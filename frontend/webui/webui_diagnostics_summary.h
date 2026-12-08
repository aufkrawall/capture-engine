// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The diagnostic summary the Settings page copies (webui_diagnostics_api.h, GET summary): what it says and what it never
// says. Pure functions over plain inputs, so tests/test_webui_diagnostics.cpp pins both halves without a runtime.
//
// Never in it: a value the schema flags secret (a stream key), the account's profile folder, its user name, the
// computer's name. The first is masked where the settings are written out; the other three are replaced in the whole
// text at the end, so a path the runtime reported, a folder setting and a process path are all covered by one rule.

#include <cstdint>
#include <string>
#include <vector>

#include "frontend/webui/webui_runtime_facade.h"

namespace ce::frontend::webui {

// Who and where this is, as text a summary must not carry. An empty member is not replaced.
struct DiagnosticIdentity {
    std::string user_profile;   // the USERPROFILE folder
    std::string user_name;      // the account name
    std::string computer_name;  // "DESKTOP-1234"
};

// The running account's identity (USERPROFILE, GetUserNameW, GetComputerNameW), as UTF-8.
DiagnosticIdentity CurrentDiagnosticIdentity();

// `text` with every occurrence of the profile folder, then the user name and the computer name, replaced - compared
// without ASCII case, because Windows spells the same folder either way. A name shorter than three characters is left
// alone: replacing "Al" inside every word would make the summary unreadable and protect nothing.
std::string RedactIdentity(std::string text, const DiagnosticIdentity& identity);

struct DiagnosticInputs {
    std::string app_version;
    std::string api_version;
    std::string windows_version;  // "10.0.26300"
    bool elevated = false;
    bool status_known = false;
    StatusSnapshot status;
    std::vector<TargetSnapshot> recent;
    bool agent_running = false;
    // The settings snapshot and the schema as the runtime wrote them (webui_settings_api.h); empty when unknown.
    std::string snapshot_json;
    std::string schema_json;
};

// The summary, not yet redacted: one fact per line, the settings last.
std::string BuildDiagnosticSummary(const DiagnosticInputs& inputs);

// "10.0.26300" from RtlGetVersion, which no compatibility shim rewrites.
std::string CurrentWindowsVersion();
// True when this process runs with an elevated token.
bool CurrentProcessElevated();

}  // namespace ce::frontend::webui
