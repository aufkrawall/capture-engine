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

## What is outstanding

1. **The hotkey-capture unit** — tag `pending-hotkey-capture`, commit `2cc73690`, based on `fd14efe5`.
   It carries the two capture routes (`webui_hotkey_routes.{h,cpp}`), the facade seam, the row control
   and its tests, and a browser step. It does not apply to the current `main`: its base predates the
   event-set rework, and rebasing it conflicts in thirteen files (the event contract, the controller,
   the fixture, the bundle). Redo it by rebasing that tag onto `main` and resolving those conflicts by
   hand — the unit is unreviewed and uncompiled, so it needs a review pass and a build either way.
2. **Compile verification of everything after the last green run.** `main` was last verified at the
   run's suite (Unit Tests Passed, 358.8 s, 17 browser steps). The commits merged after that — the
   `SetAgentLink` forward declaration and the probe body — are unbuilt. Run
   `python build.py --incremental --run-tests --skip-updates --concise` before the next unit lands.
3. **The probe body** (`6fc3d911`, `frontend/agent/agent_probe_media.{h,cpp}` and its test) links
   libavformat in a frontend unit for the first time; it was reviewed but never compiled, and its HDR
   question is recorded in its header for whoever revises the wire row.

## What was lost

Nothing. Every merged unit's content is in `main`, the run's history is in a pushed tag, and the one
unmerged unit is a pushed tag. The only thing that no longer exists as branches is this run's
per-unit branch set, which was deleted after its content was consolidated — the tags keep the commits.
