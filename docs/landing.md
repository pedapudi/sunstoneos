# Landing a branch

The coordinator uses `tools/land.py` to land a worker branch on `main`, the one integration branch. Before 2026-12-09 it was
named `main`; older records and commit messages use that name.
Workers commit in their own worktrees and hand off the branch without pushing.
The tool merges `main` into the branch, runs the checks that the change earns,
fast-forwards `main` and pushes it. The checks scale with risk: a change to
`docs/` runs three quick checks and no gate, and any other change runs the gate at landing, reusing
a passing gate when one exists (below). Add `--full-gate` to request the full
suite on the `main` tip after a code landing. `checks/land.py` checks the
tool against a temporary origin.

## Use

```
tools/land.py WORKTREE --reason TEXT [--approved-by coordinator] [--restores PATH ...] [--full-gate]
```

`WORKTREE` is the worker's own worktree, on its own `work/` branch, with every
change committed. `--reason` is the text passed to the gate. `--approved-by
coordinator` lifts the protected-path refusal and no other refusal. Only the
coordinator passes it.

Further options serve the check: `--cache`, `--main-worktree`, `--remote`,
`--wait SECONDS` (wait for the lock instead of refusing at once),
`--gate-command`, `--evidence-command`, `--links-command`, `--registry-command`,
`--affected-command` and `--full-gate-command`. Each command option also reads an
environment variable (`LAND_GATE_COMMAND`, `LAND_EVIDENCE_COMMAND`,
`LAND_LINKS_COMMAND`, `LAND_REGISTRY_COMMAND`, `LAND_AFFECTED_COMMAND`,
`LAND_FULL_GATE_COMMAND`). They exist so that the check
can replace the gate; a real landing uses the defaults.

## Checks by risk

The tool compares the diff against `main` with the glob `docs/**`.

- **Only `docs/`, evidence records included.** The tool runs `tools/evidence.py
  validate`, `tools/evidence.py sync --check` and `checks/docs-links.py` in the
  worker's worktree, and no gate. The landing record names the gate `docs-only`.
  A Markdown file outside `docs/` is code for this purpose.
- **Anything else.** The tool first runs `checks/docs-links.py` on the merged tree.
  Links cross files, so a heading renamed in a changed file can break a link in an
  unchanged one, and path-based check selection does not see that. It then starts the gate, `tools/integration-gate.py TREE LABEL
  --reason TEXT --keep-going` with `--affected BASE..TIP` or, when it reuses a
  gate (below), `--changed PATH... --record-base BASE --only CHECK...`, and runs the check of the gate declarations
  (`checks/gate-inputs.py`) beside it. The gate selects the checks whose inputs
  the diff touches and reports every failure. If that check finds a check that
  declares no `GATE_RUNS`, `GATE_BOARD` or `GATE_WAIVED`, the tool stops the gate and refuses.
  The gate's output goes to `~/.cache/sunstoneos/build/land-LABEL-gate.log`. The gate passes when it exits 0 and
  `~/.cache/sunstoneos/build/gate-LABEL/summary.txt` has a `PASS selected` line and no `FAIL` line; a refusal quotes the failing
  lines and the last 30 lines of the log, which is all there is when the gate exits at argument validation and writes no summary.

The landing runs its checks in the integration worktree `~/.cache/sunstoneos/land-integration`,
which the tool detaches at the commit to land, so a worker cannot move the tree under the landing.
The gate builds that commit in the checkout of its gate slot, usually slot 0
([validation](validation.md#select-the-integration-gate-explicitly)), so its build directories persist from one gate to
the next and it rebuilds only what changed.

## The gate runs once

A worker builds and runs the checks it changed while it works. It does not run
the affected gate after each commit: the gate runs at landing. A worker that wants
an early result runs `tools/integration-gate.py TREE LABEL --reason TEXT
--affected main..HEAD` once on a clean tree before requesting a landing.

A passing gate on a clean tree writes `gate-record.json` in its output: the git
tree it ran on, a base commit, and the checks it selected with their inputs. It
also writes a copy with its output directory under
`~/.cache/sunstoneos/gate-records/`, so the landing finds the record whatever
`--build-root` the gate used. Two kinds of gate write one:

- **A gate with `--affected BASE..HEAD`,** where `HEAD` is the commit checked
  out. The base is `BASE`. The checks it ran passed on the tree, and every other
  check has the same inputs as at `BASE`.
- **A landing gate.** It runs `--changed PATH... --only CHECK...`, and
  `tools/land.py` passes `--record-base` with the `main` commit that it merged
  into the branch. The checks it ran passed on the tree, and every other check
  has the same inputs as in the tree of an earlier usable record.

A record is usable when its base is a commit that a landing set `main` to
(`~/.cache/sunstoneos/landings.jsonl`). A usable record stands for a pass, on its
tree, of every check the gate can run and of the OS baseline build, given that
every commit a landing set `main` to passed the same. A worker gate whose range
starts at its own commit does not qualify: nothing showed that every check passed
at that commit.

The OS baseline (`sup`) is not an indexed check. Its inputs are taken to be every
path outside `docs/`. Checks that inspect an OS image do not list the OS sources
among their inputs; the baseline build is what covers a change to those sources
(`checks/check-index.py`).

At landing, the tool reads the newest 50 records and keeps the usable ones. For
each, it lists the paths where the record's tree differs from the merged tip. It
drops a record whose paths include all of another's, because that record cannot
narrow the result. For each remaining record it selects the affected checks with
`checks/affected.py --from TREE --changed PATH...`. The selection reads the
inputs in both the tip and the record's tree, as an `--affected` range reads both
endpoints. The selections run side by side, about 19 s each. Then it applies one
rule: **a check runs again only when its inputs differ from every remaining
record's tree.** A check whose inputs match one record's tree has that record's
result. The OS baseline builds unless some record's tree differs from the tip only
in `docs/`.

- If no check is selected and the baseline is covered, the closest record is the
  landing's evidence and nothing reruns. The landing record names the gate
  `reused-` and that gate's directory. The check of the gate declarations still
  runs.
- Otherwise the tool runs the gate with `--changed` over the closest record's
  paths and `--only` with the selected checks: those checks, the images they use,
  and the baseline. An empty `--only` builds the baseline alone.
- With no usable record, the tool runs `--affected BASE..TIP`, every check the
  branch affects.

A landing usually has two records: the worker's gate on its branch and the last
landing's gate. Their paths are `main`'s files since the worker merged `main`,
and the branch's own files. So the checks that rerun are those affected by both,
the only places where the merge can change a result. A file edited on both sides
differs from both trees, so its checks rerun.

Because each landing gate records the tree it landed, the next landing compares
its merged tip with that tree. The differing files are the branch's own, plus
those of any landing since then that ran no gate: a `docs/` landing, or a landing
whose files affected no check.

## Sequence

1. The tool refuses a worktree that has uncommitted or untracked files, and a
   worktree that is not on a work branch.
2. It takes the lock `~/.cache/sunstoneos/land.lock` and holds it until the push
   completes. A second lander finds the lock held and refuses; no lander waits
   unless `--wait` is given. The lock keeps `main` from moving under a gate.
3. It fetches the remote and requires the local `main` to contain the remote
   `main`, and the `main` worktree to be clean and on `main`.
4. It merges `main` into the branch with `git merge`. Any unmerged path
   stops the tool. The tool never resolves a conflict: it leaves the merge in
   place in the worker's worktree, and the worker resolves it, commits and runs
   the tool again.
5. It requires that `main` is an ancestor of the merge result and that the
   branch holds at least one commit beyond `main`.
6. It compares the diff against `main` with the protected paths (below).
   It also refuses a diff that would restore an older version of a file: for each
   path where the merged tree differs from the `main` tip, it looks up the
   blobs the path had on `main`'s first-parent history with one `git log --raw`
   over the diff's paths, and refuses when the merged blob equals an earlier
   one. Each refused path is named with the `main` commit whose version it
   restores. A deliberate revert names each path with `--restores PATH` (repeat
   the option). A landing carried older copies of 167 files that
   git merged without a conflict; this guard refuses 115 of them in 1.7 s on
   this repository, and the rest are files with no earlier blob to match.
7. It runs the checks of the diff's tier (above).
8. It requires that the worktree is still clean and unchanged. If `main`
   moved during the checks, it merges again and checks again, up to three times.
9. It fast-forwards `main` in the `main` worktree with `git merge
   --ff-only` and pushes `main` to the remote. If the push fails after the
   fast-forward, the tool reports it and the push is repeated by hand; the
   tool does not undo the fast-forward.
10. It prints the landed commit and the gate label, and appends one line to
    `~/.cache/sunstoneos/landings.jsonl` with the time, branch, landed tip, gate
    label, reason and approver. With `--full-gate`, a code landing also starts
    `tools/full-gate.py` in a new session and does not wait for it.

The tool never deletes files, never uses `git stash`, `git reset --hard` or
`git clean`, never forces a push and never pipes the output of `git merge`. It
exits with status 1 and prints `REFUSED:` and the cause for every refusal.

## The landing queue

`tools/land-queue.py` replaces the per-batch shell scripts. It exists so that the coordinator names each reviewed
branch once and does not write a wait-and-land script for it.

```
tools/land-queue.py add WORKTREE SHA --reason TEXT [--restores PATH ...]
tools/land-queue.py status
```

`add` appends an entry to `~/.cache/sunstoneos/land-queue/queue.json` and starts a detached runner if none is active.
The runner holds an `fcntl` lock on `runner.lock` for as long as it runs, so an `add` that finds the lock held joins that
runner, and no `pgrep` is involved. The runner lands entries strictly one at a time, in order, until none is queued.
Before it drops the lock for the last time it looks at the queue once more, so an entry added in that moment is not lost.

For each entry the runner refuses if the main worktree has uncommitted tracked changes. It marks the entry landed without running
`land.py` if `SHA` is already on main. It refuses unless the worktree's `HEAD` is `SHA`, or `SHA` plus only
`land.py`'s own `Merge branch 'main'` commits, each of whose second parent is on main and whose tree is the
clean automatic merge. Otherwise it runs `land.py --approved-by coordinator --reason TEXT` with the given `--restores`.

A refused entry records the last eight lines of `land.py`'s output, and the runner goes on to the next entry, because
the entries are independent. `status` prints one line per entry (id, state, worktree, SHA, note) and the path of
`runner.log`, which holds the full `land.py` output. The state is `queued`, `landing`, `landed` or `refused`. A
refused entry is queued again with a new `add`. The check's cases are in `checks/land.py`. The tool reads
`SUNSTONE_CACHE`, `LAND_QUEUE_MAIN` and `LAND_QUEUE_LAND_ARGS` only so that the check can point it at a scratch
repository.

## Evidence logs

`.gitattributes` marks `docs/evidence/*.jsonl` with `merge=union`. Each log is
append-only, so two branches that each add a record merge to a log with both, and
`tools/evidence.py validate` accepts the result. The status tables that
`tools/evidence.py sync` generates in `docs/status/*.md` are not covered: two
branches that add records to one subsystem still conflict in that table, and the
second worker regenerates it with `sync` after merging.

## The gate slots

`tools/integration-gate.py` takes one of the host's gate slots, `~/.cache/sunstoneos/gate.lock.0` to `gate.lock.N-1`, and waits
for a free one, so a direct call and a landing share the host. A landing gate (`tools/land.py` sets
`SUNSTONE_GATE_PRIORITY=landing`) goes ahead of waiting worker gates and may take slot 0, which workers never use. The full suite
takes `~/.cache/sunstoneos/gate-full.lock` instead, so that it blocks no landing and no worker's gate. The slot count, the cores
per slot and the wall-time steps that take `gate-timing.lock` are described in docs/validation.md, "Gate slots and the timing lock".

## Full suite on main

`tools/full-gate.py` runs the gate with `--full` in its own worktree,
`~/.cache/sunstoneos/full-gate-tree`, detached at the `main` tip. Request it
with `tools/land.py WORKTREE --reason TEXT --full-gate`, or run
`python3 tools/full-gate.py` directly. State the milestone acceptance gap or
shared-dependency risk that requires the full suite. A routine landing uses its
affected gate and valid prior evidence.

One run executes at a time. A request that finds another run active exits at
once without testing its requested tip. After the active run finishes, inspect
its recorded commit and rerun explicitly if the required coverage is missing.
A completed run writes `~/.cache/sunstoneos/full-gate.txt` and appends one line to
`~/.cache/sunstoneos/full-gate.jsonl` with the commit, label, duration, verdict,
failing steps and the last passing commit. A failure names the failing steps and
the commit range since the last passing run, `LAST_PASS..TIP`; the first bad
commit lies in that range.

## Protected paths

`tools/land-protected.txt` lists protected globs, one per line, each group with
a comment that states the reason. `*` matches within one path component and
`**` crosses components. The tool reads the list from `main`, so a branch
cannot widen its own permission by editing the list. A diff that touches a
protected path is refused unless `--approved-by coordinator` is given.

The list covers:

- the board runner, image preparation, USB access and USB power tools, and the
  host side of the normal-return application;
- the default-kernel scheduler and port patches;
- every source that sets a CPU, DSU, GPU or NPU clock or voltage or a PMIC
  rail: the CPU clock owner, clock leases, the performance-mode service, the
  PMIC driver, rail leases, power domains, the GPU power and clock sources,
  the media clock owner, the NPU start-up, the display PLL and DRAM
  programming;
- the storage write paths: the card write driver, the write fence and bounds
  that decide which sectors it may write, and the tools that prepare or update
  cards (the file system and the SD owner above the fence are not listed: they
  cannot write outside it);
- the landing tool, its queue and its protected list, and the gate code that
  `tools/land.py` runs from the tree being landed to decide what the gate runs
  and whether it passed (`tools/integration-gate.py`, `checks/affected.py`,
  `checks/check-index.py`, `checks/gate-inputs.py`): a branch that changed
  them would otherwise judge itself.

A new file that sets a clock or voltage, or writes storage, is added to the list
in the same commit that adds the file, and that commit is landed by the
coordinator.

## Open work: landing time

Measured on 2026-11-15: five code landings took 911 to 1252 s of gate time each and ran 385 to 436 of the 486 steps
that a full gate runs, though most of the branches changed fewer than 30 files. One landing that changed two lines of one check ran 386
steps in 911 s. The items below are ordered by the time they would save.

1. **A few shared files select most of the checks.** A change to a shared header or to `cmake/sunstone-os-core.cmake`
   selects every check that inspects a linked OS image. Since 2026-12-16 a check that only mentions another check in a
   comment, or uses a directory only as an include path, no longer inherits its files: a change to one file of the OS
   selects 10 to 30 checks where it selected about 100. What remains is a check that could skip when the linked image
   and every other input it declares are byte-identical to those of its last passing run.
2. **A branch is often gated twice.** Workers run an `--affected` gate on their branch, and the landing gated it again.
   Since 2026-12-13 the landing reruns only the checks whose inputs differ from both the worker's tree and the last
   landed tree ("The gate runs once").
3. **Explicit full suites share host resources with landing gates.** A requested `tools/full-gate.py` run holds
   its own lock but shares the host's cores with landing gates. If this contention delays a landing, schedule
   the required full suite after the affected landing checks.
4. **A full-suite failure reaches no one until a person reads it.** The 24 full-suite runs between the passing runs on
   commits e8bf93ea and 74901b408, about 12 hours apart, all failed in `checks/radio-result-channel.py`, whose test
   records carried bytes that the decoder refuses. The failure was found only when a worker's full gate hit it. `tools/land.py` could print the last full-suite verdict from
   `~/.cache/sunstoneos/full-gate.jsonl` and name the failing steps.
5. **The coordinator's landing queue is a hand-written shell script per batch.** Two scripts failed on 2026-11-15: an
   empty process ID made the wait `kill -0 0`, which tests the caller's own process group and never ends, and a guard
   read another batch's log through a relative path after the script had changed into `main`. A queue tool in
   `tools/` that takes a list of worktrees, reviewed commits and reasons, and lands them in order with the
   clean-tree, already-landed and reviewed-commit checks, would replace these scripts.
6. **Branches that edit the same files are found to conflict only at landing.** Two branches that both edited the
   deadline runtime and the owner count conflicted with a third that landed first, and each then needed a merge, its
   checks and another gate. The coordinator can run `git merge-tree` of each reviewed branch against the branches
   already queued, and order or merge overlapping branches before any of them is gated.

## Check

`checks/land.py --output DIR` builds a bare origin, a `main` worktree and
worker worktrees in the new directory `DIR`, and replaces the gate with a stub.
It covers a code landing in affected mode, the three cases of the rule above
(a reused gate, a partial rerun and the full run when no gate exists), two
landings in a row in which the second reruns only the checks its own files affect,
a worker record under a `--build-root`, two records with disjoint changes (only
the check common to both reruns; with none in common, only the baseline builds;
with a `docs/`-only side, nothing runs), a file changed on both sides, the `docs/`-only landing that runs the
evidence and link checks and no gate, a default code landing that starts no full
suite, explicit full-suite opt-in after a code landing, a landing when `main`
moves during the gate, the refusals for unmerged
paths, a failed gate, a check without gate declarations, protected paths, a dirty
worktree, a branch with nothing to land and a held lock, and the coordinator
approval. It also covers `tools/full-gate.py`, the union merge of two appended
evidence records and the gate slots of `tools/integration-gate.py`.
