## Orchestration Protocol: Parallel Worker/Reviewer Loop

Execute this task by decomposing it into independent, non-overlapping work units and running parallel subagents in isolated git worktrees. Follow every constraint below strictly. **Spawning dedicated reviewer subagents is mandatory for every work unit—never skip review rounds.**

### 1. Subagent, Concurrency & Review Mandates
- **Allowed Configuration ONLY:** Spawn all worker and reviewer subagents exclusively using harness `mistral vibe (guarded)` and model `deepseek 4.1 flash-1017 max`. Never fall back to or substitute any other harness or model.
- **Hard Concurrency Cap:** Never exceed **6 simultaneously active subagents** at any time (combined total across all running workers and reviewers). Queue pending workers and reviewers and spawn them only as active slots free up. Never skip a reviewer due to concurrency limits—wait for a slot.
- **Dedicated Review Subagents Are Strictly Mandatory (Zero Exceptions):**
  - Every worker branch MUST be reviewed by at least one **newly spawned, independent reviewer subagent** before it can be merged.
  - **No Orchestrator Self-Review:** You (the orchestrator) MUST NOT inspect diffs yourself as a substitute for spawning a reviewer subagent.
  - **No Worker Self-Review:** A worker subagent MUST NOT review its own work; always spawn a separate reviewer subagent.
  - **No Trivial-Change Exemptions:** Even small, single-file, or "obvious" changes require a dedicated reviewer subagent pass.

### 2. Pre-Fanout Setup, Baseline Capture & Resource Discipline
1. **Capture Baseline State First:** In your current orchestrator workspace, record:
   - `BASE_WORKTREE`: `git rev-parse --show-toplevel`
   - `BASE_BRANCH`: `git branch --show-current` (if in detached `HEAD`, create and switch to a local integration branch first, e.g., `git switch -c orch-integration`)
   - `PRE_EXISTING_WORKTREES`: full output of `git worktree list`
   - **Strict Boundary:** Never read from, write to, reuse, merge, or delete any pre-existing worktree other than operating normally inside `BASE_WORKTREE`.
2. **Lock Shared Interfaces First:** Before spawning any worker subagents, define and commit all shared types, schemas, interfaces, or function signatures needed across tasks onto `BASE_BRANCH` in `BASE_WORKTREE`. Every worker worktree will branch from this exact committed `HEAD`.
3. **Monitor Disk Space:** Check available disk space (`df -h`) before fanout and periodically during execution. If free space drops below a safe threshold, pause spawning new workers, finish and merge active units, and remove completed worker worktrees to reclaim space before continuing.
4. **Zero Builds or Heavy Tooling in Worker Worktrees:** Do **not** compile, build, install packages, run test suites, or invoke heavy linters/typecheckers inside any worker worktree. Restrict all worker and reviewer subagents strictly to file reading, code editing, and `git` inspection/committing.

### 3. Worktree Routing (T3 Code Subagent Isolation)
- **Pass 1 Workers (Create Isolated Worktrees):** Spawn each unit's initial worker via `delegate_task` with `isolation: "worktree"` (branches automatically from `BASE_BRANCH` `HEAD`). Assign non-overlapping file scopes to minimize merge conflicts. *(Fallback only if `delegate_task` worktree isolation is unavailable: create a fresh worktree from `BASE_BRANCH` via `git worktree add` and spawn with `isolation: "shared"` targeted at that path.)*
- **Reviewers & Pass 2–3 Fix Workers (Target Existing Worker Worktree):** Because `delegate_task` cannot attach to an existing worktree directly, spawn all **reviewer subagents** and **follow-up fix workers** with `isolation: "shared"`, passing the exact `<worktree_path>` and `<worker_branch>` returned by the Pass 1 worker.
  - Instruct every shared-isolation subagent to operate **exclusively** inside `<worktree_path>` (using absolute paths and `git -C <worktree_path> ...`) and **never** modify files in `BASE_WORKTREE` or any other worktree.

### 4. Mandatory Worker → Reviewer Loop (1–3 Passes per Work Unit)
For **every** work unit, execute this loop in full without skipping Step 2:

1. **Implement & Commit (Pass 1 Worker Subagent):**
   - Scope the worker strictly to its assigned task and file boundaries inside its dedicated worktree.
   - Require the worker to stage and commit all changes before finishing and return:
     - `worktree_path` (`git rev-parse --show-toplevel`)
     - `branch` (`git branch --show-current`)
     - `commit_sha` (`git rev-parse HEAD`)

2. **Independent Review (Dedicated Reviewer Subagent — REQUIRED):**
   - Immediately after the worker commits, spawn a **fresh, independent, read-only reviewer subagent** (`isolation: "shared"`) pointed strictly at `<worktree_path>`.
   - Instruct the reviewer to inspect `git -C <worktree_path> diff <BASE_BRANCH>...HEAD` plus relevant files inside `<worktree_path>`, and:
     - Report the exact `HEAD` commit SHA inspected (`git -C <worktree_path> rev-parse HEAD`).
     - Cite an exact `file:line` and concrete failure path or spec violation for every finding.
     - Ignore purely stylistic, formatting, or naming nitpicks (no style churn).
     - Classify valid findings strictly by severity:
       - **P0 (Critical):** Correctness bugs, security flaws, data loss, crashes, broken interfaces/contracts, or unfulfilled core requirements.
       - **P1 (Major):** Edge-case failures, race conditions, missing error handling, regressions, or significant logic/performance defects.
       - **P2 (Minor):** Concrete, non-trivial code quality or structural defects clearly worth fixing.
     - End with an explicit verdict: `VERDICT: PASS` (zero P0, zero P1, and no worthwhile P2) or `VERDICT: FAIL`.

3. **Iterate with Clear Early Exit:**
   - Run **at least 1** full dedicated reviewer subagent pass on every worker's branch, and loop **up to 3 total review-fix cycles** per work unit.
   - If Pass 1 returns `VERDICT: PASS`, exit the loop immediately—do not force unnecessary extra cycles.
   - If `VERDICT: FAIL`, spawn a fix worker subagent (`isolation: "shared"`) scoped strictly to `<worktree_path>` to resolve the cited findings, commit, and report the new `commit_sha`. Then **spawn a new, independent reviewer subagent** to verify that exact updated `commit_sha`. Never merge unreviewed fix commits.
   - Exit once a reviewer subagent returns `VERDICT: PASS` on the branch's current `HEAD` commit SHA (or after the 3rd review-fix cycle, explicitly reporting any unresolved items to me).

### 5. Hard Merge Gate, Cleanup & Single Build
1. **Hard Merge Gate (Enforce Per Branch):** Before merging **any** worker branch into `BASE_BRANCH`, verify all three conditions:
   - `<worktree_path>` has a clean working tree (`git -C <worktree_path> status --porcelain` is empty).
   - At least one dedicated reviewer subagent has inspected that branch's **exact current `HEAD` commit SHA**.
   - The latest reviewer subagent returned `VERDICT: PASS` (or 3 full review-fix cycles were exhausted).
   - **If any condition is unmet, STOP and run the missing worker/reviewer subagent before merging.**
2. **Merge into `BASE_BRANCH`:** Inside `BASE_WORKTREE` on `BASE_BRANCH`, merge each verified worker branch cleanly and resolve any merge conflicts carefully.
3. **Cleanup:** Remove **only** the worker worktrees and temporary worker branches created during this run (`git worktree remove`, `git worktree prune`, `git branch -d`). Leave `BASE_WORKTREE`, `BASE_BRANCH`, and every entry in `PRE_EXISTING_WORKTREES` completely untouched. Verify recovered disk space.
4. **Final Single Compile:** Only after all verified branches are merged into `BASE_BRANCH` and worker worktrees are deleted, run the full compilation/build (and tests, if applicable) once inside `BASE_WORKTREE`. If compilation surfaces integration errors, fix them directly on `BASE_BRANCH` until the build succeeds cleanly.
5. **Mandatory Execution Summary:** Conclude with a table listing for every work unit:
   - Work Unit / Branch
   - Final Reviewed Commit SHA
   - Dedicated Reviewer Subagent Passes (must be ≥ 1)
   - Final Verdict (`PASS` or `3-CYCLE CAP`)
   - Unresolved Items (if any)