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
5. The run's own history is kept in two pushed tags: `pre-squash-2026-12-06` (the 141 commits, one per
   unit and fix) and `pending-hotkey-capture` (the unit that did not merge, below).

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
   **Known gap:** the unit's browser step went with the conflicting `test_webui_e2e.py`, so the control is pinned by
   the route tests and the row source, not by a browser run.
2. **The compile is verified.** `SetAgentLink`'s forward declaration and the probe body both build; the probe needed
   the FFmpeg headers wrapped in `extern "C"` (this build's copies carry no guard of their own, and the objects were
   referencing mangled names the import libraries do not export), a `avformat_find_stream_info` pass when a container
   reports no duration, and a refusal log that labels a Windows code as Win32. One probe row was rewritten after
   measuring that a trailer-less matroska cannot be opened at all: it is a damaged capture, not a zero-length one,
   and the fixture cannot express the intended state.
   The whole suite is green at that commit: `Unit Tests Passed`, 401.2 s, zero failures, the browser steps included.

## What remains

The plan's pages that no unit has built yet: the Games page with Add game (which needs the two discovery ops wired
through `AgentLink`), the rest of Library (slice 2's `media_segment`, `Range`, `thumbnail` and the page), and
Benchmarks (slice 3's extractor and page). Nothing is lost: those are unstarted, not damaged.
