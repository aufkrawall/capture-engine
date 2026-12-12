# Web UI run, 2026-12-06: how it landed, and what is left

This page records how the Web UI plan's work was consolidated onto `main`, why the first push was
rejected, the workflow that fits this repository's rules, and what still has to be done. It exists so
the next run does not rediscover any of it.

## The rules `main` is under

Two rulesets, both active and both scoped to the default branch:

| Ruleset | Rules | Bypass |
| --- | --- | --- |
| `Protect main` (20594351) | `deletion`, `non_fast_forward`, **`required_linear_history`** | none; `current_user_can_bypass` is `never` |
| `Review main` (20600266) | `pull_request`: 0 approvals, thread resolution required, `allowed_merge_methods` = `squash`, `rebase` | the owner, `always` |

Two consequences, both observed rather than assumed:

- **A branch carrying merge commits cannot be pushed to `main`.** `required_linear_history` is what
  produced `GH013: This branch must not contain merge commits` for this run's history.
- **A direct push works only because the owner bypasses the PR rule.** That bypass is a convenience
  for a solo repository, not a workflow: it skips the review the other ruleset exists to ask for.

Neither rule should be weakened. Linear history is the repository's contract, and the PR rule already
says which integrations are allowed: squash or rebase, never a merge commit.

## What this run did when it hit the rule

1. The orchestration protocol merges each unit with `git merge --no-ff`, so the run's `main` held about
   twenty merge commits.
2. `git push origin main` was rejected by `required_linear_history`. Nothing was lost: the rejection
   happens before the remote accepts anything.
3. As an immediate fallback the same commits were pushed to a temporary branch,
   `webui-session-2026-12-06`, so the work existed off-machine while the history question was settled.
   That branch has been deleted again.
4. The consolidation: `git merge --squash pre-squash` onto `origin/main` produced one commit
   (`1833c886`), which fast-forwards, so `main` stayed linear and no force-push was needed. The probe
   body followed as a second commit (`6fc3d911`) because its content applied without conflict.
5. The run's own history was kept in two pushed tags, `pre-squash-2026-12-06` (the 141 commits, one per
   unit and fix) and `pending-hotkey-capture` (the unit that did not merge, below), renamed to
   `archive/2026-12-06-pre-squash` and `archive/2026-12-06-hotkey-unit` on 2026-12-12 and **retired the
   same day**: they cluttered the repository's tag list, and by then nothing depended on them. The
   squash carried the run's whole delta - 346 files changed, 47582 insertions, 634 deletions, the
   squash commit's own diffstat - and the
   one artifact the unit's port had dropped - its browser step - landed as `test_8m`, together with the
   `js/boot.js` guard that step needs. The 1.3 MB bundle of both lines stays at
   `build/webui-run-2026-12-06.bundle` (gitignored), and the commits also survive in this checkout's
   `refs/t3/orchestration-v2/checkpoints/*`.

## The workflow to use instead

- **Integrate a unit linearly, one unit at a time, as it passes its review.** Inside the unit's
  worktree: `git rebase main`, then fast-forward `main` to it; or from `main`: `git merge --squash
  <branch>` plus a commit. Both satisfy `required_linear_history`; neither rewrites anything.
- **Never rewrite `main` mid-run.** Squashing a trunk that open branches were based on removes their
  merge base: every later integration then diffs against the old commit and conflicts where it has
  nothing to say. This run hit exactly that — the hotkey unit conflicted in thirteen files because
  `main` had been squashed after it was branched.
- **Push a tag before squashing anything.** A tag is not a branch, so it survives the rule and costs
  nothing: it is the difference between "the history is collapsed" and "the history is gone".
- **If a PR is wanted, squash-merge it.** The ruleset's `allowed_merge_methods` makes a merge commit
  impossible from a PR as well, which is the same contract stated twice.

## What was outstanding, and is now done

Both items this page listed were finished the same day, on the consolidated `main`:

1. **The hotkey-capture unit landed** (`590852a0`, its own commit, plus `44b94387`). The unit's commit was
   cherry-picked, and the thirteen conflicting files kept `main`'s side because the event plumbing it edited had
   been rebuilt and reviewed since, with the `hotkey` event already published. The port still needed two things the
   conflicts had removed: the fixture's `BeginHotkeyCapture`/`CancelHotkeyCapture` overrides, without which its
   scripted runtime was abstract, and `webui_hotkey_routes.cpp` in the test source list, without which the link had
   nothing to resolve against. `WebUiHotkeyRoutes` passes its ten rows.
   **Gap closed 2026-12-12.** The unit's browser step had gone with the conflicting `test_webui_e2e.py`; the suite now
   carries it as `test_8l` (a row records the chord the runtime reports, as an unsaved change) and `test_8m` (a running
   capture keeps the shell's Ctrl+K and the section tabs out of the chord, and a canceled one keeps the combination).
   Restoring `test_8m` found the piece the thirteen kept files had dropped: `js/boot.js`'s `ce.hotkeyCapture.active()`
   guard in `bindKeyboard`, without which Ctrl+K opened the palette during a capture. Both steps pass against the
   browser fixture; removing that guard makes `test_8m` fail on the palette assertion.
2. **The compile is verified.** `SetAgentLink`'s forward declaration and the probe body both build; the probe needed
   the FFmpeg headers wrapped in `extern "C"` (this build's copies carry no guard of their own, and the objects were
   referencing mangled names the import libraries do not export), a `avformat_find_stream_info` pass when a container
   reports no duration, and a refusal log that labels a Windows code as Win32. One probe row was rewritten after
   measuring that a trailer-less matroska cannot be opened at all: it is a damaged capture, not a zero-length one,
   and the fixture cannot express the intended state.
   The whole suite is green at that commit: `Unit Tests Passed`, 401.2 s, zero failures, the browser steps included.

## What remains

**Every page of the plan is built.** Standalone icons, 1A, 1B, 1C, 1D, Library slice 2 in full (the `probe_media`
listing, `media_segment`, the `Range` 206 path, the `thumbnail` op and its 256 MiB LRU cache, and the page itself) and
slice 3 in full. The gate is green at this state: build, unit tests, the browser suite, the Python self-tests, both
size ratchets, and clang-tidy at 157 with nothing above its baseline.

`media_segment` now carries the audio selection the plan asked for - a chosen track, or a CPU mix of all of them, with
FLAC/AAC/Opus copied and ALAC/PCM encoded - so the page's track switcher is real and the sentences that said the
choice was missing are gone from every page.

"Open in the default player" is now its own op: `open_external` (row 13) hands one admitted path to `ShellExecuteW`
with the "open" verb as the desk user, `POST api/v1/library/open` is its route, and the lightbox's "Open in your
player" is a real press beside "Show in folder" rather than a substitute for it.

What is still open is smaller than a page, and each item is a deliberate decision rather than an omission:

- **The hotkey capture's browser step**, lost when the e2e file conflicted during the port; and **the Library page's
  reveal, rename and recycle** are pinned in C++ rather than driven from the browser, because the fixture's press
  counter is shared by every step in its class and a row that passes only in isolation is worse than no row. (The page's
  fourth action, "Open in your player", is driven from the browser: one press at the end of the Library row.)
- **Two Games rows**: the generation-restart branch in the listing, and four add refusals (413 body, over-long path,
  a non-writable value, a negative revision).
- **`frontend/webui/webui_runtime_facade_capi.cpp` is 878 lines**, recorded in `tools/file_size_baseline.json` - the
  last file over the ceiling that is not the DXGI-shared split. The split is owed.
- **157 clang-tidy warnings** in four named families (the baseline comment lists them with the reason each is
  deliberate: shared log helpers that want a format attribute, analyzer null findings whose guard is a bool argument
  to another header's predicate, `unchecked-optional-access` under an earlier `ASSERT_*`, and throwing static
  initialisers).

## The lint sweep, 2026-12-07

`--lint` had not run in any gate for weeks, and it was red for two independent reasons. Both are settled, and the
numbers are worth recording because they say what the tree actually was:

- **clang-tidy 3186 -> 155 warnings.** The 3186 were not 3186 problems: a header included by 275 translation units
  reported each of its nine sites 275 times, and LLVM 22 had switched on four bugprone checks that fired on the COM
  and D3D idioms throughout `hook/`. Fixing those nine sites in `hook/pacing/reflex_limiter_detail/translation_wrapper.h`
  removed 2475 of the count; the four remaining families (missing format attributes on the shared log helpers,
  analyzer null findings whose guard is a bool argument to another header's policy predicate, `unchecked-optional-access`
  under an earlier `ASSERT_*`, and throwing static initialisers) are named in the baseline with their reasons.
- **The baseline now records the analyzer's version** (`clang_tidy_version`) and the scope it was measured over, and a
  run on a different analyzer says so before the regression list. That missing fact is what made a toolchain bump look
  like 2 700 new defects.
- **File size:** the CDP split brought `tools/tests/test_webui_e2e.py` back under the ceiling; the facade file above is
  the remaining recorded debt.

Four lessons from it, all expensive to relearn:

1. `python build.py --no-build --format` rewrites line endings across the whole checkout (~1 941 files). It is not a
   formatting command in this tree; never run it.
2. A worker's lint recipe that strips the path with `sed 's/^.*captureproject[\/]//'` is wrong inside
   `.t3/worktrees`, where the checkout sits under a uuid; it silently reports zero sites for every directory.
3. **Source-shape tests pin dead code.** Two rows (`test_inject_capture_source_part2.cpp` and
   `test_graphics_api_reporting_source.cpp`) were asserting the existence of a detour whose installer an automated
   dead-code sweep had removed in October. Deleting the dead code is what turned them red, and the honest fix was to
   pin the evidence that still runs, not to restore the corpse.
4. Deletions and cast changes need a compiled product before they are believed. Two of the four units could not run a
   build in their sessions; both needed fixes the first real gate found.

## Open at the stop: the audio unit's review findings

The run was stopped deliberately with the plan's text implemented and one review still open. `62b7cdba` (the
segmenter's audio choice and mix) was reviewed independently and returned FAIL with **no P0 and no P1** - the mix's
timeline is the file's own, video and audio share it, and nothing drifts or drops a track's head - but with three P2s
and five P3s that are not fixed. A fix unit was started and then cancelled at the user's request, so its branch
`fix-audio-review-findings` may hold partial work and should be inspected before it is trusted or discarded.

The three P2s, each with the invariant a fix has to restore:

1. **A silent track wedges a piece.** `Track::ended` is set only in `Drain`, so mid-stream every track counts as live;
   a track whose packets all lie outside the current piece pins the mix window's front and the leading track then runs
   past the 10 s window, so the piece is refused. A piece must never fail because one track is silent inside it.
2. **The probe can write a record the library route rejects,** and because the route reads the whole info document at
   once, one bad record makes the file unreadable in the page rather than just its track list. Whatever the probe can
   write, the route must read - a record the probe cannot describe honestly should not be written at all.
3. **`-1` regressed for a codec that is neither copyable nor decodable.** `-1` means "the audio the file already
   holds", which was a plain remux before this work; it must never enter the encode path.

The five P3s: the resampler's delay and tail are unaccounted; the sum has no headroom, so two loud tracks clip; the
switcher can show a selection the player is not using; a `.lnk` inside an admitted folder can open a target outside the
roots; and `kMaxAudioTrackBytes` is declared and unused.

Unproven even with those fixed: ALAC is pinned by the codec policy and the PCM path it shares rather than by decoding a
real ALAC file, and the Opus/FLAC copies are proven by demuxing the segment rather than by decoding it in a browser.
