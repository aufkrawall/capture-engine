// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The event set of the page's stream (llm-wiki/webui-plan.md 5.6): the names, the payload of each event, and the
// one translation from what the runtime reports into the document a page reads. The page (assets/js/api.js,
// boot.js) spells the same names, so a rename cannot reach only one of the two sides.
//
// `status` is built where its content lives (the router's status document); every other event below is written here,
// so there is exactly one place that decides what a page is told. `toast` is the exception with no writer at all: no
// product path publishes one today, the page still listens for it, and tests and the fixture server send one through
// `WebUiServer::PublishEvent`.
//
//  `recording` - the recording state changed, or a file was finalized or recovered:
//      {"phase":"started|stopped","state":"starting|live|stopping|idle",
//       "mode":"video|replay_buffer|audio|none","recordingId":N,"file":"","message":""}
//      {"phase":"finalized|recovered|failed","recordingId":N,"file":"<leaf name>","message":"<why it failed>"}
//      `phase` is what happened; `state` and `mode` are the status document's own closed names and are carried by
//      the two transition phases only, because the runtime reports them only there. `failed` covers a recording that
//      could not be finalized and a repair that itself failed. `file` is a leaf name: the folder is the user's own
//      business (frontend/app/runtime_notice.cpp says the same about its balloon).
//  `replay` - a saved or failed replay clip:
//      {"ok":true,"recordingId":N,"file":"clip.mp4","message":"<what a degraded save lost, or empty>"}
//      {"ok":false,"recordingId":0,"file":"","message":"<why it failed>"}
//  `screenshot` - a taken or failed screenshot:
//      {"ok":true,"file":"shot.png","count":2,"message":""}
//      {"ok":false,"file":"","count":0,"message":"<why it failed>"}
//      `count` is how many files one capture wrote; a page that shows one name shows the first.
//  `hotkey` - a capture ended: {"combo":"CTRL+SHIFT+F10"}. The empty string is a capture that was canceled or timed
//      out: the combo the runtime sends is its config text, never a browser key name.
//  `command` - a command the runtime admitted has finished:
//      {"request":N,"ok":true|false,"canceled":true|false,"message":"<why not>"}. `canceled` is a person who said no
//      to a permission window, which is an answer and no failure.
//      `request` is the id the admitting route answered (a settings apply answers {"revision":..,"request":N}), so a
//      page waits for the one it started: a settings commit is written on the engine thread after the route has
//      already answered, and only this event says whether config.ini took it.
//  `settings` - the settings revision changed: {"revision":N}, the revision the snapshot document carries.
//  `agent` - the desktop-user agent's state. No publisher yet: AgentHost (frontend/agent/agent_host.h) exposes
//      `running()` and the error of a refused Start, not a state a page could show, and no route asks the seam. The
//      name is reserved here so the page's list and the server's cannot drift apart; nothing publishes it today.
//
// A page must survive an event it does not know and a payload it cannot read (assets/js/boot.js): the documents
// above are the contract, and a missing member is read as "nothing to show", never as an error.

#include <cstdint>
#include <string>

#include "frontend/webui/webui_sse.h"

namespace ce::frontend::webui {

// The names on the wire, in one place: the server and the page use these eight.
namespace event_names {
inline constexpr char kStatus[] = "status";
inline constexpr char kToast[] = "toast";  // no publisher in the product; the page and the tests still name it
inline constexpr char kSettings[] = "settings";
inline constexpr char kRecording[] = "recording";
inline constexpr char kReplay[] = "replay";
inline constexpr char kScreenshot[] = "screenshot";
inline constexpr char kHotkey[] = "hotkey";
inline constexpr char kCommand[] = "command";
inline constexpr char kAgent[] = "agent";
}  // namespace event_names

// The runtime events a page acts on. The C API's own numbers stay in the adapter that knows them
// (webui_runtime_facade_capi.cpp): a name here is what the page needs, not what the ABI calls it.
enum class RuntimeEventKind {
    RecordingState,      // CE_EVENT_RECORDING_STATE
    RecordingFinalized,  // CE_EVENT_RECORDING_FINALIZED
    RecordingRecovered,  // CE_EVENT_RECORDING_RECOVERED
    ReplaySaved,         // CE_EVENT_REPLAY_SAVED
    Screenshot,          // CE_EVENT_SCREENSHOT
    HotkeyCaptured,      // CE_EVENT_HOTKEY_CAPTURED
    CommandCompleted,    // CE_EVENT_COMMAND_COMPLETED
};

// One runtime event as the page sees it: plain data, so this layer never includes an ABI type (invariant 2) and a
// test writes an event without a runtime. `state` and `mode` carry the status document's own names, which is what
// the page switches on; both stay empty on the kinds that report neither.
struct RuntimeEvent {
    RuntimeEventKind kind = RuntimeEventKind::RecordingState;
    bool ok = true;  // the runtime's outcome for Finalized, Recovered, ReplaySaved and Screenshot
    std::string state;
    std::string mode;
    uint64_t recording_id = 0;
    uint32_t file_count = 0;  // Screenshot: how many files one capture wrote
    std::string file;         // leaf name, never a folder
    std::string message;      // the runtime's diagnostic, empty when it had none
    std::string combo;        // HotkeyCaptured: the config text of the captured chord, "" = canceled
    uint64_t request = 0;     // CommandCompleted: the request id the admitting call answered
    bool canceled = false;    // CommandCompleted: not ok because the person declined
};

// The event `event` publishes, as the document webui_events.h documents above. False for a kind this build does not
// publish (a caller then publishes nothing at all, never a placeholder).
bool DescribeRuntimeEvent(const RuntimeEvent& event, SseEvent& out);

// The `settings` payload for `revision`, built from the status snapshot's own reading so a page cannot be told a
// revision that the document beside it disagrees with.
std::string DescribeSettingsRevision(uint64_t revision);

}  // namespace ce::frontend::webui
