// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// The Library page's own routes: the one place the routes (webui_library_routes.cpp, webui_library_actions.cpp) and the
// page (assets/js/library.js) agree on (the web UI plan, section 13 slice 2 item 5).
//
//  GET /api/v1/library?limit=<count>
//      The media the three folders of the settings hold: `SettingsPaths::output_dir` (recordings),
//      `replay_dir` (replays) and `screenshot_dir` (screenshots), each paged out of the desktop-user agent's
//      `list_folder` at its own page size. No query names a folder, so this address cannot be pointed at one.
//      `limit` is for a caller that shows only the newest few (Home): at most that many items, and of each folder only
//      as many of its newest entries are read as that needs, in whole pages. Absent means every file up to the bounds.
//
//      {"available":true,"truncated":false,
//       "items":[{"kind":"recordings","folder":"Videos",
//                 "name":"capture_20261207T101010123Z_p4242_s0.mp4",
//                 "path":"C:\\Users\\Public\\Videos\\capture_20261207T101010123Z_p4242_s0.mp4",
//                 "size":734003200,"capturedMs":1765012345678,"modifiedMs":1765012407000},
//                {"kind":"screenshots","folder":"Pictures",
//                 "name":"screenshot_20261207T101011123Z_p4242_s0.png","path":"...","size":812345,"capturedMs":...,
//                 "pair":{"name":"screenshot_20261207T101011123Z_p4242_s0.avif","path":"...","size":191234}}]}
//      {"available":false,"message":"..."}      the runtime answered no settings paths: nothing to list
//
//      `kind` is the folder the item lives in, and it is what a rename, a recycle or a reveal names. `folder` is that
//      folder's own name for the page's sentence; no item carries a path that the mutation routes would accept, so a
//      page cannot hand one back as a folder. `path` is what the two serve paths of this header's neighbours take
//      (`api/v1/library/thumbnail`, `api/v1/library/media`, `api/v1/library/segment`, `api/v1/library/image`), exactly
//      as the agent's own listing named it: the page hands it back and the agent admits it again on every use.
//      `capturedMs` is the UTC capture time the runtime writes into every name it publishes
//      (`common/capture/reserved_capture_output.cpp`: `<prefix>_YYYYMMDDTHHMMSSmmmZ_p<pid>_s<seq>.<ext>`), or absent
//      for a name that does not carry one (a file renamed by hand, a file copied in from elsewhere). It is a fact of
//      the name and not of the file. `modifiedMs` is the file's last write time out of the agent's own listing
//      (FindFirstFileW, so no file is opened to learn it), absent when the file system named none; the page dates a
//      name without a capture time by it. `network` is true for a file on a network drive and absent otherwise: the
//      page can leave those without a picture. `pair` is the HDR variant of the same capture:
//      `screenshot_encoding.cpp`'s combined policy publishes the HDR AVIF and the SDR PNG under one shared name seed,
//      so the two files differ only by extension. The item's own name is the SDR PNG when both exist - it is the one
//      every machine can picture - and the HDR AVIF is `pair`. A capture that published only the AVIF (the "preserve
//      source" policy) is the item's own name and has no pair. `truncated` true means at least one folder holds more
//      files than one document carries (`kMaxItems`, or `limit`) or than the agent's listing was read for; the
//      files left out are the oldest ones. `items` are newest first, by `capturedMs` or else `modifiedMs`, so a page
//      that shows only a few takes the front of the list. `problem` is present when one folder could not be read and
//      the files of the others are listed without it: a sentence for the page. `inProgress` is true for a file the
//      runtime may still be writing - a staging name (`kStagingPrefixes`) while a recording is starting, live,
//      stopping or being finalized - and absent otherwise: the page asks for no picture and no probe of it, and the
//      file reappears under its final name once the runtime publishes it. A staging file found while nothing is being
//      written is one a failed publication left behind, complete and listed like any other.
//      -> 400 {"error":"invalid_request"}       a `limit` that is not a number from 1 to kMaxItems
//      -> 501 {"error":"not_implemented"}       this build's agent has no folder listing
//      -> 502 {"error":"library_unreadable"}    the agent answered a frame this route cannot read
//      -> 503 {"error":"no_agent"}              no desktop-user agent is running to list it
//      -> 409 {"error":"folder_refused"}        the agent refused every folder (its sentence says which rule)
//
//  GET /api/v1/library/info?path=<utf-8 path>
//      What the file is, out of the agent's `probe_media`: the container it reports, its duration, the frame size,
//      whether a video or an audio stream is present, and one record per audio track. The op is the only caller of that
//      body in the product, and this address is the only caller of the op.
//
//        {"container":"mp4","durationMs":61234,"width":2560,"height":1440,"video":true,"audio":true,
//         "audioTracks":[{"index":0,"codec":"aac","channels":2,"sampleRate":48000,"language":"und",
//                         "title":"System audio"},
//                        {"index":1,"codec":"flac","channels":1,"sampleRate":48000,"language":"eng","title":""}]}
//        -> 400 {"error":"invalid_request"}  no `path`, or one over kMaxPathBytes
//        -> 404 {"error":"media_unavailable"} the agent refused the probe (not one of its folders, a link, a folder,
//                                             gone) - the sentence names the rule and never the path
//        -> 409 {"error":"in_progress"}      the file is one the runtime may still be writing (`inProgress` above);
//                                             the thumbnail, media and segment routes answer it too
//        -> 501/502/503                      as the listing above (502 also covers a frame this route cannot read)
//
//      `audioTracks` is what the segment route's `audio` parameter selects from: `index` is the ordinal that parameter
//      takes, and the records come in the file's own order. A file with more tracks than the op reports says so by
//      listing fewer than it holds - the op truncates at its own bound rather than refusing - and a file with one track
//      is listed as one, which is what lets the page draw a switcher only where a choice exists. The record itself is
//      the agent's (agent_protocol.h, ReadAudioTrackRecord), so this route cannot refuse a track the op would answer: a
//      `channels` or a `sampleRate` of 0 is the file naming none, `language` is the file's own tag or "und", and
//      `title` is the file's own name for the track or "".
//
//  GET /api/v1/library/image?path=<utf-8 path>&v=<version>
//      One picture's bytes, for the lightbox: a screenshot is shown at its own size, which the thumbnail route's
//      bounded box cannot be. The desktop-user agent opens the file (`open_for_read`), the tray reads the handle it
//      duplicates out of the agent's process, and the body is that read - so an elevated tray serves what the person at
//      the desk could read and nothing more (invariant 3).
//
//      `v` is the page's own word for the version of the file (its write time and size). An address that carries one
//      changes with the file, so the browser may keep the answer for an hour (`kVersionedImageCacheControl`): walking
//      back and forth through screenshots, and the neighbours the full-size view asks for ahead of time, then cost one
//      read each. Without it the answer is not stored, as every other answer of this header.
//
//        -> 200 image/png | image/jpeg | image/avif    the file's bytes, unrewritten
//        -> 400 {"error":"invalid_request"}     no `path`, or one over kMaxPathBytes
//        -> 415 {"error":"unsupported_type"}    a path whose extension is not a picture this address serves
//        -> 413 {"error":"image_too_large"}     a picture over kMaxImageBytes; the sentence names its size
//        -> 404 {"error":"media_unavailable"}   the agent refused the open
//        -> 500 {"error":"image_read_failed"}   the file changed under the read, or the kernel refused it
//        -> 501/502/503                        as the listing above
//
//  POST /api/v1/library/rename    {"folder":"recordings","name":"capture_....mp4","to":"opening.mp4"}
//        -> 200 {"name":"opening.mp4"}          the name the agent's move answered (its own canonical spelling's leaf)
//        -> 400 {"error":"invalid_body"|"invalid_name"}   no `folder`, no `name`, no `to`, a folder that is not one of
//                                             the three, a name over kMaxNameBytes, or a name with a separator, "." or
//                                             "..", a trailing dot or space, no extension, or an extension that is not
//                                             the source's own
//        -> 409 {"error":"rename_refused"}      the agent's refusal, in its own sentence (which never carries a path)
//        -> 501/502/503                        as above
//
//  POST /api/v1/library/recycle   {"folder":"screenshots","name":"screenshot_....png"}
//        -> 200 {"size":812345}                 the bytes the item occupied, as the agent measured them before the
//        shell
//                                             moved it to the Recycle Bin
//        -> 409 {"error":"recycle_refused"}     the agent's refusal
//        -> 400/501/502/503                    as above
//
//  POST /api/v1/library/reveal    {"folder":"recordings","name":"capture_....mp4"}
//        -> 200 {"name":"capture_....mp4"}      the item is selected in an Explorer window
//        -> 409 {"error":"reveal_refused"}      the agent's refusal
//        -> 400/501/502/503                    as above
//
//  POST /api/v1/library/open      {"folder":"recordings","name":"capture_....mp4"}
//        -> 200 {"name":"capture_....mp4"}      the file is open in the program Windows associates with it, started
//                                              by the agent as the desk user: the double-click, not the folder
//        -> 409 {"error":"open_refused"}        the agent's refusal, in its own sentence - the shell's own code is
//                                              in it when the shell would not start the program
//        -> 400/501/502/503                    as above
//      `reveal` and `open` are two actions and not two spellings of one: reveal shows the file in an Explorer
//      window and touches no association, open hands the file to whatever program the desk user's machine opens it
//      with. The page offers both, and neither stands in for the other.
//
// Why a mutation names a folder and a file rather than a path: a path the page carried back would be a path the page
// could invent, and the four mutations are the routes that change a person's files. The name is validated here (the
// rules below), the path is joined here from the settings folder the `folder` word resolves to, and the agent admits
// the result exactly as it admits every path. A sentence never carries a path back: the agent's refusals name a rule,
// and this route never adds what it joined.
//
// None of the seven reads a settings *edit*, starts a capture or walks a folder beyond the listing the agent pages. The
// listing is one folder enumeration per page in another process, a probe is one demuxer run there, a picture is one
// `ReadFile` of at most kMaxImageBytes from a handle the agent leased, and each mutation is one op that the agent's own
// bounds already cover.

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "frontend/agent/agent_protocol.h"

namespace ce::frontend::webui::library_api {

// The seven paths, complete: the page builds its addresses from these and never from a literal of its own.
constexpr std::string_view kListPath = "/api/v1/library";
constexpr std::string_view kInfoPath = "/api/v1/library/info";
constexpr std::string_view kImagePath = "/api/v1/library/image";
constexpr std::string_view kRenamePath = "/api/v1/library/rename";
constexpr std::string_view kRecyclePath = "/api/v1/library/recycle";
constexpr std::string_view kRevealPath = "/api/v1/library/reveal";
constexpr std::string_view kOpenPath = "/api/v1/library/open";

// The query parameters of the two read addresses and the three body members of the mutations.
constexpr std::string_view kPathParameter = "path";
constexpr std::string_view kFolderMember = "folder";
constexpr std::string_view kNameMember = "name";
constexpr std::string_view kToMember = "to";

// The three folders, in the order the page shows them. `kind` is the word a mutation carries: it resolves to one of the
// settings folders, so a request names a folder this build knows and never a spelling of one.
constexpr std::string_view kRecordings = "recordings";
constexpr std::string_view kReplays = "replays";
constexpr std::string_view kScreenshots = "screenshots";
// The one kind a mutation can name, for the refusal sentence that lists them.
constexpr std::string_view kFolderWords = "recordings, replays or screenshots";

// What a recording, a replay and a screenshot are named here: the containers the runtime writes and the page can either
// play (mp4, mov, mkv - the first two natively, the third over the segment route) or picture (png, avif, jpg, jpeg).
constexpr std::string_view kVideoSuffixes[] = {".mp4", ".mov", ".mkv"};
constexpr std::string_view kImageSuffixes[] = {".png", ".avif", ".jpg", ".jpeg"};
// The one picture extension a capture publishes beside another: the HDR variant of an SDR PNG (screenshot_encoding.h).
constexpr std::string_view kHdrSuffix = ".avif";
constexpr std::string_view kSdrSuffix = ".png";
// The prefixes a recording and a replay carry until the runtime publishes them under their final name
// (common/capture/reserved_capture_output.h kRecordingStagingPrefix, kReplayStagingPrefix; a test keeps them equal).
constexpr std::string_view kStagingPrefixes[] = {"capture_stage", "capture_replay_stage"};

// The three Content-Types the picture address answers.
constexpr std::string_view kPngContentType = "image/png";
constexpr std::string_view kJpegContentType = "image/jpeg";
constexpr std::string_view kAvifContentType = "image/avif";

// The bounds. `kMaxNameBytes` is the protocol's own per-string bound for a name a page carries, so a name this route
// would word is one the agent's codec can still carry; a longer one is refused here.
constexpr size_t kMaxNameBytes = agent::kMaxNameBytes;
// A path is a Windows path at three bytes a code unit, which is why the serve paths use the agent's own bound.
constexpr size_t kMaxPathBytes = 32767 * 3;
constexpr size_t kMaxBodyBytes = 8 * 1024;

// The listing's budget: the agent's own page bound, this route's page count and the records one document carries. A
// folder past it answers `truncated` instead of reading for longer. The agent reads a folder once per listing and hands
// it out page by page, so ten thousand files are one enumeration and 40 round trips on this PC, and about 3 MB of JSON.
constexpr int64_t kFolderPageEntries = agent::kMaxFolderPageEntries;
constexpr size_t kMaxItems = 10000;
constexpr int kMaxFolderPages = static_cast<int>(kMaxItems / static_cast<size_t>(kFolderPageEntries)) + 1;
constexpr std::string_view kLimitParameter = "limit";

// One picture a person opens in the lightbox: the largest file this address will hold in one body and read in one
// `ReadFile`. An 8K screenshot is at most 7680 x 4320 x 3 bytes, about 95 MiB before PNG makes it smaller, so this is
// room for any screenshot of today's displays and the same bound a media segment has. A larger one is refused with its
// size rather than cut.
constexpr uint64_t kMaxImageBytes = 128ull * 1024ull * 1024ull;
constexpr std::string_view kVersionParameter = "v";
constexpr std::string_view kVersionedImageCacheControl = "private, max-age=3600, immutable";

// The container word `probe_media` answers is a demuxer's name ("mp4", "matroska"), so a bound of 32 printable bytes is
// the whole of what this build carries: a longer one is two builds disagreeing, not a container.
constexpr size_t kMaxContainerBytes = 32;

// The stable error codes, one per answer in the contract above.
constexpr std::string_view kInvalidRequestCode = "invalid_request";
constexpr std::string_view kInvalidBodyCode = "invalid_body";
constexpr std::string_view kInvalidNameCode = "invalid_name";
constexpr std::string_view kUnsupportedTypeCode = "unsupported_type";
constexpr std::string_view kImageTooLargeCode = "image_too_large";
constexpr std::string_view kMediaUnavailableCode = "media_unavailable";
constexpr std::string_view kImageReadFailedCode = "image_read_failed";
constexpr std::string_view kFolderRefusedCode = "folder_refused";
constexpr std::string_view kLibraryUnreadableCode = "library_unreadable";
// The runtime answered no settings paths, so one of the three folders has no address a request could be joined to.
constexpr std::string_view kLibraryUnavailableCode = "library_unavailable";
// The agent's own failure, whatever it was asked for: a cache folder it could not name, a picture it could not write, a
// move the kernel refused for a reason of its own. The same code the Library's picture route uses, because a page reads
// "the agent could not do it" the same way wherever it meets it.
constexpr std::string_view kAgentFailedCode = "agent_failed";
constexpr std::string_view kRenameRefusedCode = "rename_refused";
constexpr std::string_view kRecycleRefusedCode = "recycle_refused";
constexpr std::string_view kRevealRefusedCode = "reveal_refused";
constexpr std::string_view kOpenRefusedCode = "open_refused";
// A file the runtime may still be writing: no picture, probe or piece of it is built until it is published.
constexpr std::string_view kInProgressCode = "in_progress";
constexpr std::string_view kInProgressSentence =
    "Capture Engine is still writing this file. It opens here once it has been saved under its final name.";
// Shared with the Library's serve paths, the Games page and the Benchmarks page: one code for "the agent is not
// running", because a page reads that state the same way wherever it meets it.
constexpr std::string_view kNoAgentCode = "no_agent";
constexpr std::string_view kNotImplementedCode = "not_implemented";

// The three folders a request can name, and the kind of file each holds.
enum class FolderKind {
    Recordings,   // SettingsPaths::output_dir
    Replays,      // SettingsPaths::replay_dir
    Screenshots,  // SettingsPaths::screenshot_dir
};

}  // namespace ce::frontend::webui::library_api
