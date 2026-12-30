# The Library page (web UI, slice 2)

Status: built. The grid, the lightbox, the player and the seven routes described here are in the tree, and
`llm-wiki/webui.md` carries the server, the shell and the other pages. Last verified: 2026-12-23 (listing, grid, picture caching)
against the sources named here; the rest 2026-12-08.

## What it is

`js/library.js` is the page module `js/boot.js` mounts for Library (the placeholder it used to show is gone; the
lightbox's markup is `js/library_dialog.js`, which the page asks for its nodes), and `webui_library_api.h` is the
contract it speaks: seven addresses, one listing document, and one status per agent answer.
`js/player.js` is the transport it plays recordings through. The three folders are the settings' -
`SettingsPaths::output_dir`, `replay_dir` and `screenshot_dir` - and nothing on the page can name another one.

| Path | Owns |
| --- | --- |
| `frontend/webui/webui_library_api.h` | the contract: `GET api/v1/library` (the media of the three folders), `GET .../info?path=` (one file's probed facts), `GET .../image?path=` (one picture's bytes), `POST .../rename`, `.../recycle`, `.../reveal`, `.../open` (the four mutations), and every status of each |
| `frontend/webui/webui_library_routes.{h,cpp}` | the listing, the probe and the picture read: the paging out of `list_folder`, the probe's five fields, and one `ReadFile` of at most `kMaxImageBytes` from the handle the agent leased |
| `frontend/webui/webui_library_actions.cpp` | the four mutations: the body they read, the name rules they apply, the path they join from the settings folder, and the sentence each agent answer becomes |
| `frontend/webui/webui_library_internal.h` | the folder words, the name rules, the capture time the runtime writes into every name, the folder listing record and the one answer each agent status maps to - the two halves share all of it |
| `frontend/webui/assets/js/library.js`, `assets/js/library_dialog.js`, `styles/library.css` | the page - when a listing is read, which file is open - and the lightbox's own markup |
| `frontend/webui/assets/js/library_grid.js`, `assets/js/library_item.js`, `assets/js/library_days.js` | the filter row, the day sections and the tiles, kept across listings and built on scroll; the wording of one record; the day groups |
| `frontend/webui/assets/js/player.js` | the transport decision (`decide`, pure) and the MSE player that walks a file in bounded pieces |
| `tests/test_webui_library_routes.cpp`, `tests/test_webui_library_actions.cpp` | the route rows, over `FakeRuntime` and a scripted `AgentLink` |
| `tests/webui_library_browser_fixture.h`, `tools/tests/webui_library_steps.py` | the browser fixture's own three folders and the browser step that drives the page |

## The Library page (slice 2, item 5)

`js/library.js` is the page module `js/boot.js` mounts for Library (the placeholder it used to show is gone), and
`webui_library_api.h` is the contract it speaks: seven addresses, one listing document, and one status per agent answer.

- **The grid** is the media the settings' three folders hold - `SettingsPaths::output_dir`, `replay_dir` and
  `screenshot_dir` - as one list, each tile carrying the agent's thumbnail and the file's own facts: the name the runtime
  wrote, when it was captured, how large it is, and which folder and kind it is. The capture time is read out of the name,
  because that is where the runtime writes it (`<prefix>_YYYYMMDDTHHMMSSmmmZ_p<pid>_s<seq>`, UTC to the millisecond) and
  a name without a seed - a file renamed by hand, a copy from elsewhere - is dated by the write time the agent's listing
  carries (`modifiedMs`, 2026-12-09), and only a file with neither shows no time. The grid is grouped by calendar day,
  newest first (`js/library_days.js`: Today / Yesterday / weekday / date, labels in `en-GB` whatever the browser's
  locale, a last "Undated" group), so the listing's alphabetical order is no longer what the page shows. The filter row is All / Recordings / Replays /
  Screenshots, and a kind is the folder the file lives in: the replay folder defaults to the output folder, so the
  runtime's own `_replay` prefix is what tells a replay from a recording inside one folder, and two folders that name one
  directory are listed once (the comparison folds ASCII case and trailing separators).
- **The listing** pages `list_folder` at the agent's own page size (255 entries), one folder at a time, up to 10,000
  records in one document; past that the answer says `truncated` and the page says that older files are not listed. The
  agent hands a folder out newest write first, and the document is newest first by capture time, else write time. There
  is no stored index: a listing is one `FindFirstFile` walk per folder, which opens no media file, so a new capture costs
  a walk and never a second look into the files already there. `?limit=` is Home's (six files, one page per folder).
  Until 2026-12-23 a page was 15 entries and the document ended at 240 per folder and 320 in all.
- **What a new listing changes on the page (2026-12-23, `js/library_grid.js`).** A tile is keyed by its path and stays the
  same node while its record is the same, so a refresh or a change of the filter moves nothing, loads no picture again and
  keeps the keyboard's focus. Tiles are built in lots of 120: an element below the last one is watched by an
  `IntersectionObserver` and re-watched after every lot, because an observer reports a change and not a state. The count,
  the filters and the full-size view's walk use the whole listing. Only the newest listing request is drawn (a recording
  ends with two events), and returning to the browser tab reads the folders again.
- **HDR pairs.** A screenshot is not always one file: with the combined colour policy the runtime publishes the 10-bit
  4:4:4 AVIF and the BT.709 SDR PNG of one capture under one shared name seed (`screenshot_encoding.cpp`), so the two
  differ only by extension. The listing joins them: the SDR PNG is the tile's own file - it is the one every machine can
  picture - and the AVIF rides along as `pair`, which the lightbox offers as "Show the HDR version". A capture the
  runtime published as AVIF alone (the "preserve source" policy) is its own record with no pair, and an SDR capture has
  no second file at all: one PNG, which is what a screenshot shows today.
- **The lightbox** is a `<dialog>`, so Escape and the focus trap are the element's own. A picture is shown from
  `api/v1/library/image` at its own size. A recording is played by `js/player.js`: natively from `api/v1/library/media`
  when the browser demuxes the container (one bounded Range answer at a time, so a multi-gigabyte file is never one
  body), or in fragmented-MP4 pieces from `api/v1/library/segment` over Media Source Extensions, which is the path a
  Matroska recording needs, because the runtime's default container is Matroska and no browser demuxes it. The player
  asks `MediaSource.isTypeSupported` about every codec string this build can write before it appends anything, keeps a
  bounded window of media ahead of the playhead, and cuts its pieces by weight (about 40 MB, from the file's average
  first and the last piece's own weight after that); a piece the agent refuses as too large is halved. A browser keeps
  about 150 MB of picture, six seconds at 200 Mbit/s: an append it has no room for (`QuotaExceededError`) is kept and
  tried again as the playhead moves. The page never removes media close to the playhead itself, because a removal that
  ends inside a group of pictures takes the whole group (the browser's own eviction knows where it begins). A file
  neither path can play gets a placeholder with the reason and "Open in your player", never a dead `<video>`.
  Proven with real captures on 2026-12-11: 3840x2160 10-bit full-range AV1 at 120 fps, 160 Mbit/s at its start, played
  and seeked in Chromium at full rate.
- **The tracks a file holds, and choosing between them.** `probe_media` reports the container, the duration, the frame
  size, whether a video and an audio stream are present, and one record per audio track (`index|codec|channels|rate|
  language`), which `GET .../info` carries as `audioTracks` - the record is read by the agent's own
  `ReadAudioTrackRecord`, so a track the op answers is a track this route cannot refuse. A recording with two or more
  tracks therefore gets a real switcher: **The mixed track** (`audio=-2`), one entry per track named by its ordinal and
  its own facts, and **The file's own audio** (`audio=-1`), which is the entry it opens on because that is the selection
  the walk was started with. A choice is a different
  recording to the agent, so the walk is re-opened at the playhead with `preferSegments` - only a segment carries a
  chosen track, so a native `<video>` would have shown the old sound under the new label. A file with one track draws no
  switcher and names that track in its facts row instead, and a browser without a fragmented type gets a sentence that
  says the file plays as it stands: a control that cannot change anything is a lie with a handle on it.
- **The four actions** are the mutations the tree had no route for. **Rename** is a name field in the lightbox. **Move to
  Recycle Bin** takes two presses, because it is the one action that changes the folder on disk. **Show in folder** is the
  agent's `reveal`: an Explorer window with the file selected. **Open in your player** is the agent's `open_external`:
  `ShellExecuteExW` with `SEE_MASK_FLAG_NO_UI` and the "open" verb (refusing folders and `.lnk` shortcuts, and
  reporting the real `GetLastError` Win32 code on failure), so the file starts in whatever program Windows associates
  with it, as the desk user. The last two are deliberately two actions and not two spellings of one - a folder window is
  not a player, and a
  player is not a folder - and each is offered only where it means something: a screenshot has no player, because it is
  already on screen, so it gets "Show in folder" and not the other. Each action names a file by its folder word and its
  name and never by a path; the route validates the name (no separator, no "." or "..", no trailing dot or space, no
  character a file name cannot hold, an extension this page lists, and for a rename the extension the file already has),
  joins it to the settings folder and hands the pair to the agent, whose refusal becomes the answer's own sentence. A
  picture also offers **Save a copy**, a `download` link to its own bytes - the one file this page can hand over whole.
- The page re-reads the listing when the runtime announces a `screenshot`, a `replay` or a finalized `recording` - a new
  file in a folder the page is showing - and when its stream reconnects. It keeps no state a later request has to agree
  with, which is why nothing here is an edit and nothing can conflict. Clicking a finished capture or screenshot tile on
  Home passes its path via a one-shot `ce.library.openPath(path)` handoff before navigating to `#library`, so Library
  opens that exact entry in the lightbox as soon as the listing loads (in-progress staging files show a toast on Home
  instead of navigating).

Tests: `tests/test_webui_library_routes.cpp` pins the listing (three folders in one document with their kinds, leaves,
sizes and capture times; a note, a folder and the second variant of a pair left out; one folder serving both video kinds
by name; a name without a seed and one with a month 13 carrying no time; the cursor and page size the agent receives; the
page budget and its `truncated`, a folder of 765 files, `limit`; a frame that promises more records than it carries; every agent answer of the
listing with its own status; no settings paths at all), the probe (its five fields and one string, the document it
becomes, a refusal, and three frames this build cannot read) and the picture read (its bytes and its type, an extension
that is no picture, the 128 MiB bound, a refused open, no agent). `tests/test_webui_library_actions.cpp` pins the four
mutations: the exact two paths a rename sends, the nine spellings a mutation refuses without asking the agent at all, the
recycle's bytes and the reveal's and the open's name, the agent's refusal reaching the page with no path in it, a missing
settings folder, unreadable replies, and the router's own dispatch. Both run over `FakeRuntime` and a scripted `AgentLink`, so nothing
lists a real folder or moves a file. `tools/tests/test_webui_assets.py` runs `js/player.js`'s decision under node with
injected capability answers: the native path when the container is playable, the fragmented path when only the codecs are,
`preferSegments` moving a playable container onto that path when a switcher asked for a track, and `none` when neither is -
the case that makes the page offer the file to the person's own player. The same harness runs `js/library.js`'s
`audioChoices`: the mix first, one entry per track in the file's order, the ordinal as the value the segment route takes,
and the file's own audio last. The audio switcher's wiring (four options, the file's own audio selected because that is
what the walk started with, a change reaching the agent with `audio=1`, the
walk re-opening as the fragmented path) is `tools/tests/webui_library_steps.py`'s browser row, against the fixture's
scripted two-track probe.

## HDR pairs, and what a screenshot shows today

A screenshot is not always one file. With the combined colour policy (`Screenshot.screenshot_color_space`, default
`both`) the runtime publishes the 10-bit 4:4:4 AVIF and the BT.709 SDR PNG of one capture under one shared name seed
(`screenshot_encoding.cpp`: "Both variants publish under one shared name seed, so the pair differs only by extension"), so
the two differ only by their extension.

The listing joins them: the SDR PNG is the tile's own file - it is the one every machine can picture - and the AVIF rides
along as `pair`, which the lightbox offers as "Show the HDR version". A capture the runtime published as AVIF alone (the
`auto` policy, which preserves the source) is its own record and has no pair, and an SDR capture has no second file at
all: one PNG, which is what a screenshot shows today. Nothing here invents a second variant.

## Library thumbnails (slice 2, item 4)

Which tiles ask, and when, is `js/thumbnails.js` (2026-12-11): the preference `thumbnails` (`all`, `local` = not for items
the listing marks `"network":true`, `off`), one request at a time, visible tiles first, and none while the lightbox plays.
Several at once had let one slow share occupy both workers of `WebUiWorkerPool`, which the listing and the player need too.
`agent_file_ops` keeps one folder reading per page walk instead of re-reading the folder for every page. A tile may be
attached as often as the page draws: one that waits, has its picture or was refused one is left alone, and
`ce.thumbnails.retry()` (Refresh, a reconnect) lets the refused ones ask again, with `retry=1` because the agent remembers a file without a
picture for ten minutes. The box is 640x360 since 2026-12-23: a
tile is 220 to 440 CSS pixels wide, so 320 would be soft on a scaled display.

**A recording still being written (2026-12-12).** Home re-lists its recent captures on every `recording` event, so at a
stop it listed the `capture_stage_` file and asked for its thumbnail while the media process finalized it; that read
made the final rename fail (session `20261212_100830`, `recording-output-paths.md`). One rule now owns "being written":
`library_detail::IsCaptureBeingWritten` (`webui_library_internal.h`) - a staging name (`library_api::kStagingPrefixes`,
the whole prefix in front of the seed, kept equal to `reserved_capture_output.h` by a test) while the runtime's status
says starting/live/stopping or `finalizing_count > 0` (no status counts as writing). The listing marks such a file
`"inProgress":true`; `js/thumbnails.js` gives it no picture address, Library and Home show "Being written" and the tile
opens nothing. The info, thumbnail, media and segment routes refuse it with `409 in_progress` before any agent call and
log `[WebUI.Library] in_progress refused route=<route> name=<leaf>`; a listing that sees staging files logs
`[WebUI.Library] listing staging_files=N in_progress|left_behind`. A staging file while nothing is written is a failed
publication's leftover: listed, probed and played like any recording. Tests: `tests/test_webui_library_in_progress.cpp`
and the node harness `ThumbnailBehaviourTest` in `tools/tests/test_webui_assets.py`. Since the same day the reservation
also refuses every open that does not share delete, and FFmpeg's file opens share delete, so a read of a capture file can
no longer block its rename at all; this rule keeps half-written files out of the page.

The Library grid draws one picture per tile, and that picture is what this section is about. `webui_thumbnail_api.h`
is the contract, `frontend/webui/webui_thumbnail_routes.{h,cpp}` is the route, and the picture itself is made by the
desktop-user agent (`llm-wiki/webui-agent.md`, "The thumbnail operation and its cache"): this process never reads a
recording, which is what invariant 3 asks of a tray that may be elevated.

`GET /api/v1/library/thumbnail?path=<absolute path>&width=<pixels>&height=<pixels>&mtime=<milliseconds>` answers one
picture. `path` is the recording as the listing carried it; the route does not resolve it - the agent admits it exactly
as it admits every other path, and a path outside the folders the settings name is its refusal, answered as `404
not_found` with the agent's own sentence (a file that is gone, a link, a folder and a file neither Windows nor this build
can picture all read the same way, because every one of them is about the file rather than about the request). `width` is
the column's width (default 320, accepted up to 4096): the agent clamps it to the widths it stores - 96, 160, 320, 960,
1920, 2560, 3840 - so a recording costs a bounded number of files however many pixels a page asks for, and the answer's own size
travels back in `X-CE-Width`/`X-CE-Height` rather than being assumed. `height` is the box's height (0 = a square box of
the width), and the picture keeps its own aspect inside it, so a 16:9 frame in a square box answers 320x180. `mtime` is
the last write time the listing knows (`modifiedMs`; the capture time only for a record without one - before
2026-12-09 it was always the capture time, so every thumbnail logged a disagreement): a hint the agent compares with
the file and never an input, so a page cannot make
an answer stale by sending an old one - the cache key is the file's own identity, size and time.

A tile asks for 960x540. An opened recording shows that picture at once and then, after the probe has answered, asks for one the
width of the screen (`ce.thumbnails.sharpen`), which becomes the poster. Both come from the shell, so they show the same moment:
measured 2026-12-30 on a 4K recording, it answered 1920 and 3840 px in 0.13-0.2 s and never enlarged a 720p one. Only opened recordings
get the large picture, because the cache is capped.

The answer is the picture's bytes with `Content-Type: image/png` or `image/jpeg` (the agent's own type, `png` for a shell
thumbnail that is transparent and `jpeg` for everything else), a cache rule and the security
headers every answer carries (`nosniff` in particular: a picture is never sniffed into something else). The cache rule is
where this route departs from the API's `no-store`: an address that carries `v` equal to a known `mtime` changes with the
file, so it is kept for a day (`immutable`), and one without it names a path that can be re-recorded, so it gets a minute.
`api/v1/library/image` follows the same idea: with `v` (write time and size, `imageUrl` in `js/library.js`) an hour,
without it nothing. That cache is also what makes `js/library_viewer.js` look ahead: after the picture on screen it asks
for the next one in the walking direction and then the one behind, one at a time. The session prefix is part of every
address, so none of this outlives a session; the agent's cache does. A route that
sets its own `Cache-Control` is one the server leaves alone (`webui_server.cpp`), so the route applies the rest of the
header set itself.

Where the bytes come from: the agent's cache, `%LOCALAPPDATA%\CaptureEngine\webui_cache\thumbs` of the
desktop user, capped at 256 MiB and keyed by (volume serial, file index, size, write time, box).
The reply's string 0 is the path the
agent wrote, and the route proves it before it opens anything: the file is opened, asked for its own final path through
the handle, and accepted only when that path is inside *this* process's cache folder (canonicalized through
`AgentRoots::Add`, so the comparison is the admission's own rule and a link planted in the folder cannot name another
file), only when it is not a folder, and only when its size on disk is the byte count the reply claims and is at most 8
MiB (`kMaxPictureBytes`, the agent's own storage bound, asserted against it where the contract is written). A reply that
fails any of those is `502 agent_failed` with a sentence about the answer - the file is not sent, and no byte of it is
read. The tray and the agent run as the same person, so both compute one folder; a tray running as another account
(over-the-shoulder elevation) computes another one and refuses to serve a picture from a folder it does not own, which is
that same 502 rather than a read it should not make.

The statuses, and what each means for the page:

| Answer | Meaning |
| --- | --- |
| `200` + picture | the tile's image; `X-CE-Width`/`X-CE-Height` are its real size |
| `404 not_found` | the agent refused: not one of the folders, a link, a folder, gone, or no picture could be made |
| `400 invalid_request` | no `path`, a `path` over the bound, a number that is not one, a width or height above 4096 |
| `405 method_not_allowed` | anything but GET or HEAD |
| `501 agent_not_implemented` | this build has no `thumbnail` body |
| `502 agent_failed` | the agent's own failure (a cache folder it could not create, a picture it could not write), or an answer this build cannot serve |
| `503 agent_unavailable` | no desktop-user agent is running in this session |

`GET /api/v1/library/thumbnail` is another request whose cost is a pipe round trip in another process (invariant 7 lists
it with the Games ones): a cache hit is one small file read there, a miss is one keyframe decode or one shell call inside
the agent's own bounds. Nothing in this process rasterizes, encodes or touches the recording.

Tests: `tests/test_webui_thumbnail_routes.cpp` drives the route over the fake facade and a scripted `AgentLink`, with the
cache folder injected as the test's temporary directory (so no row writes into the account's own `%LOCALAPPDATA%`). It
pins the served picture byte for byte with its type, its geometry headers, its cache rule and `nosniff`; the `jpeg` arm;
the exact request the agent receives (three fields and one string, the page's own numbers unclamped); the agent's refusal
as `404` with its own sentence; a picture outside the cache folder refused without a byte being sent; a reply whose byte
count disagrees with the file refused; a type, a size and a field count this build cannot read; the six `400` rows (no
path, an empty path, a width that is not a number, 0, over the bound, a negative or unreadable `mtime`) with the assertion
that none of them reached the agent; `405`; `503` with no agent; `501` for an op without a body; `502` for the agent's own
failure; and the router's own dispatch, so the address is this route rather than the router's `404 not found`.

## The Library page's serve paths (slice 2, part 1)

These are the two addresses that hand out media, which the Library page (`js/library.js`, "The Library page" below)
plays from. `frontend/webui/webui_media_api.h` is their whole contract and `webui_media_routes.{h,cpp}` is the
code; `frontend/agent/agent_media_segment.{h,cpp}` is the op the second one asks, documented in
`llm-wiki/webui-agent.md`.

`GET /api/v1/library/media?path=` serves one bounded byte range of an MP4 or a MOV - the containers a browser demuxes on
its own, which is why the page plays those directly. It asks the agent for `open_for_read` and reads the *duplicated
handle*, so an elevated tray reads what the person at the desk could read and nothing more; the file's length comes from
the handle (`GetFileSizeEx`), never from the wire. The answer is always a 206: a request with no `Range` header asks for
`bytes=0-`, so a multi-gigabyte recording is served in pieces a browser asks for one at a time rather than in one body
this server would have to hold. A range wider than `kMaxRangeBytes` (8 MiB) is answered with its first 8 MiB and a
`Content-Range` that says so. A range outside the file, a second range, another unit or a last byte before the first is a
416 carrying `Content-Range: bytes */<size>` and a sentence naming the length; a container the address does not play is a
415; an open the agent refused is a 404 with the route's own sentence and no path in it; no agent is a 503; a file that
changed under the range is a 500 and never an answer whose `Content-Range` promises bytes the body does not carry.

`GET /api/v1/library/segment?path=&start=&end=&index=&count=` streams one piece of `media_segment`: index 0 is the
fragmented MP4 init segment and 1..count are the media segments of `[start, end)`. The route reads its own bounds first
(1..32 segments, 10 minutes per slice, a range that ends after it starts) and answers a 400 that names the number it got
wrong; then it asks the agent, reads the file the reply names - checking that the file's length is the length the reply
promised and no more than `kMaxSegmentBytes` - and answers `video/mp4` with `X-CE-Segment-Index` and
`X-CE-Segment-Sealed`, the op's own "this slice reached its end" flag. The agent's answers keep their own statuses:
422 (`segment_too_large` when the refusal carries `AgentRefusalCode::SegmentTooLarge`, otherwise `segment_refused`)
with its sentence for a refusal (only `segment_too_large` makes `player.js` halve its piece size, restored on walk
restart; other 422 and 502 answers fail immediately), 501 with its sentence for a build that has no segmenter (which
is also what a build without FFmpeg answers), 502 when it failed or answered a frame this build cannot read, and 503
when no agent runs. `player.js` joins buffered seeks within 500 ms of `nextMs` so frame-rounded buffered ends do not
restart an active walk.

Both are reads: no settings edit is opened, no capture or encoder is touched, and the request gate's per-session cookie
is the whole of what admits them (CSRF is asked only of a mutating method). Neither logs a line; a refusal that needs a
record is the agent's own.

Where to look when a recording will not play:

- **The player says the format is not supported.** `webui_media_api.h` serves `video/mp4` and `video/quicktime` only,
  and it decides the container from the type `open_for_read` answered, not from the file's name: a Matroska file named
  `.mp4` is a 415 here (its type is `video/x-matroska`). Those files are the segment route's: their bytes are re-muxed
  into fragmented MP4 there.
- **A range answers 416.** The sentence names the file's length and the answer carries `Content-Range: bytes */<size>`,
  so the page can correct itself. A 416 for a request the page believes correct usually means the file changed under it
  (a recording still being written) or that its last byte was computed from a stale length.
- **A segment answers 501.** The agent has no segmenter in this build: either `CE_WEBUI_MEDIA_SEGMENT=0` (a tree
  assembled without FFmpeg) or the op is not installed, which `grep "media_segment.Install" frontend/agent/agent_main.cpp`
  answers. The page's fallback is "Open in your video player", not an empty window.
- **A segment answers 422 with the agent's sentence.** The agent refused the range or the path: "The path is not inside
  one of the folders the settings name." means the path lies outside every configured media root (root changes in
  settings automatically replace the agent before the next call; see below), and a sentence about the recording ending
  before the range means the page asked past the file's own duration. `error: "segment_too_large"` means the slice
  exceeded `kMaxSegmentBytes` and tells the player to split into smaller pieces.
- **A segment answers 502.** Either the agent failed (its own debugger line names the step) or its file was not the
  length it promised, which is two builds disagreeing and not something a person can fix from the page.
- **The range answers 404 and no path appears in the sentence.** That is deliberate: the agent's refusal facts are
  about a file the person picked, and a route's answer must not turn a desktop file name into page text. The agent's own
  gated line (`op open_for_read refused: <reason>`) is where the reason is.

## Tests

`tests/test_webui_library_routes.cpp` pins the reading half: the listing (three folders in one document with their kinds,
leaves, sizes and capture times; a note, a folder and the second variant of a pair left out; one folder serving both video
kinds by name; a name without a seed and one with a month 13 carrying no time; the cursor and page size the agent
receives; the page budget and its `truncated`, a folder of 765 files, `limit`; a frame that promises more records than it carries; every agent
answer with its own status; no settings paths at all), the probe (its five fields and one string, the document it becomes,
a refusal, and three frames this build cannot read) and the picture read (its bytes and its type, an extension that is no
picture, the 128 MiB bound, a refused open, no agent).

`tests/test_webui_library_actions.cpp` pins the four mutations: the exact two paths a rename sends, the nine spellings a
mutation refuses without asking the agent at all, the recycle's bytes and the reveal's and the open's name, the agent's
refusal reaching the page with no path in it, a missing settings folder, unreadable replies, the router's own dispatch,
the address `open` has of its own (a press of it is an `open_external` request and never a `reveal` one), and the three
assumptions the page rests on - the shell loads `js/library.js`, `js/library_dialog.js`, `js/player.js` and
`styles/library.css`, and the page asks for the seven paths the contract declares.

`tools/tests/test_webui_assets.py` (with `tools/tests/webui_player_harness.py`) runs `js/player.js`'s decision,
`seekPlan` tolerance (500 ms), and MSE walk retry/restore behavior under node with injected capability and fetch
doubles: the native path when the container is playable, the fragmented path when only the codecs are, `none` when
neither is, halving only on `422 segment_too_large` with `pieceMs` restored on seek restart, and immediate failure on
`422 segment_refused` / `502`.

The player names the recording's length on the `MediaSource` (`source.duration`) as soon as the buffer is open: a piece
says nothing about what follows it, and without it the seek bar ends where the buffer does. A seek that restarts the walk
also forgets the last piece's weight, because a light place's 10 s pieces are refused as too large at a heavy one.

HDR (checked 2026-12-11 with a synthetic AV1 PQ/BT.2020 clip in Brave, Windows HDR off): the piece keeps the color
description and the browser tone-maps it (100/203/1000 nits became 134/187/248 of 255). Native output on an HDR desktop
is untested.

`CE_WEBUI_FIXTURE_REPLAY=<path>` makes the fixture's replay a real recording of this PC, read where it lies, for a look at
what a browser does with it.

`tools/tests/test_webui_e2e.py` drives the page in a browser over the fixture's own three folders
(`tools/tests/webui_library_steps.py`): the grid and its facts, the filter row, the picture at its own size and its HDR
variant, the mocked-segmenter fallback (`test_8g`), and a real-segmenter end-to-end step (`test_8h`, backed by
`tests/webui_library_real_media.h` and real `AgentProbeMedia`/`AgentMediaSegment` into an isolated temp cache root) that
decodes a 12-second 160x96 H.264 + 2-track PCM Matroska recording across two contiguous fMP4 pieces in Chromium's
MediaSource pipeline, performs a buffered seek without restarting fetches, and switches to the CPU mix (`-2`) and track
2 (`1`) while preserving the playhead.

**The fourth action, driven from the browser.** "Open in your player" is the one action the step presses, because its
press counter is the fixture's own and a single press at the end of one row does not depend on the order the suite runs
in: the step reads the `library` report, presses the button, waits for the opens to rise and asserts that reveal's count
did not move - so a press that only looked like it acted, or one that reached `reveal` instead, is red.

**What that step does not cover, and why.** Reveal, rename and recycle are pinned end to end in C++
(`tests/test_webui_library_actions.cpp` walks each through the router, the name rules, the agent's answer and the route's
own sentence), but they are not driven from the browser: each needs the fixture's press counter at a known value, and
that counter is shared by every step in the class, so a browser row that drove them passed alone and failed in the suite.
A row that only passes in isolation is worse than no row. Driving them from the browser wants a counter the fixture
resets per step; until then the page's wiring of them - the two-press recycle, the rename field keeping the extension,
the toast - is covered by the route suite's own fixture, not by a browser.

## Failure modes worth knowing

- **A Library recording will not play, and the lightbox says the segmenter is missing.** `webui_media_api.h` plays
  MP4 and MOV natively and nothing else, so a Matroska recording - the runtime's default container - is the segment
  route's: `501` means this build has no `media_segment` body (a tree assembled without FFmpeg), `422` is the agent's
  refusal of the range or the path (its sentence says which), and `502` is two builds disagreeing or a segment file the
  tray would not read back (`[WebUI.Media] segment read refused: <reason>`, below). The page's answer in all three cases
  is the same: the sentence, and "Open in your player" to hand the file to the person's own player (or "Show in folder"
  for the folder it is in).
- **The Library lists nothing.** Read the sentence above the grid: "Your folders hold no recordings, replays or
  screenshots yet." is three folders without media, "No recordings here. Choose All to see the rest." is the filter row,
  "The folders hold more than this page lists" is a folder past the sixteen-page budget (the list is its start in the
  agent's order), and "CaptureEngine does not know where your media is." is a runtime that answered no settings paths.
  "Your media folder could not be read." is the agent's refusal, and its own `op list_folder refused: <reason>` debugger
  line names the rule. A folder the settings changed is not that refusal any more: the session compares the settings'
  roots before every agent call and replaces the agent when they differ (`[WebUI.Agent] the settings name other folders`).
- **A Library tile shows the placeholder instead of a picture.** The agent's `thumbnail` refused that file: a Matroska
  recording whose keyframe it could not decode, a picture the shell has no handler for, or a file that moved since the
  listing. The tile is still a tile - the facts are the listing's, not the picture's - and the lightbox still opens it.
- **The Face camera preview says the camera is not available.** That is the runtime's answer for every device: `ce_camera_preview_frame` (`runtime/api/runtime_preview.cpp`) validates its arguments and answers
  `CE_E_UNSUPPORTED` until the device unit behind it lands. The route turns that into 503 with the
  `camera_unsupported` code and the pane shows the sentence, so nothing in the page is broken. The other two answers
  have their own words: "A recording is using the camera" (409) while a recording or the replay buffer holds the
  device, and "No camera with that name is connected" (404) for a Camera row whose name or id matches no camera in
  the runtime's list.
- **A picture over the bound.** `api/v1/library/image` reads at most 128 MiB (an 8K screenshot; 32 until 2026-12-23) and answers `413` with the file's own size
  past that; the thumbnail route covers the tile either way, so a huge picture still has a picture on the grid.
- **Pieces of a recording play from 0, or stall at every piece boundary.** Each piece comes from a fresh mp4 muxer, so
  `agent_media_segment.cpp` sets `frag_discont`, `use_editlist=0` and `avoid_negative_ts=make_non_negative`: without
  them the muxer moves every piece's first packet to 0 (its `make_zero` default) and the SourceBuffer stacks all pieces
  at the start. A piece's pictures are written one behind and timed by their successor, because a Matroska demuxer
  invents a one-tick duration for a SimpleBlock and the hole that leaves at every boundary stalls Media Source playback.
  `tests/test_webui_agent_media_segment_pieces.cpp` reads pieces back the way a player appends them and pins both.
- **A segment answers 502 with `[WebUI.Media] segment read refused: outside_cache`.** The tray reads a segment with its
  own, possibly elevated, token, so `webui_agent_cache_file.h` opens with `FILE_FLAG_OPEN_REPARSE_POINT`, rejects any
  `FILE_ATTRIBUTE_REPARSE_POINT` or directory or multi-link handle before traversal, and proves the normalized final
  path lies inside the segment cache this process computes (`agent_cache_folder.h`,
  `%LOCALAPPDATA%\CaptureEngine\webui_cache\segments`) before a byte is read; a symlink, junction or hard link planted
  in the folder, or an agent naming another file, is refused. A tray running as another account computes another folder
  and refuses every segment, exactly as thumbnails do.
- **The player refuses a recording with "cannot decode the codecs".** `js/player.js` opens its SourceBuffer for the type
  the init segment's own sample entries name (`fragmentTypeOf`: `avc1`/`hvc1`/`av01` and `mp4a`/`Opus`/`fLaC`), checked
  with `MediaSource.isTypeSupported`; the sentence means this browser has no decoder for that pair (HEVC without
  hardware support is the usual one).
