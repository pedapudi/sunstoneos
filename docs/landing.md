# Landing a branch

The coordinator uses `tools/land.py` to integrate a worker branch into `main`.
Workers commit in their own worktrees and hand off without pushing. The tool
merges `main` into the branch, runs the checks required by the changed paths,
fast-forwards `main` and pushes to `origin`. [Documentation changes](#checks-by-risk)
run local checks. Code changes reuse passing integration-gate records where
valid and run the remaining affected checks. Pass `--full-gate` to launch the
full suite on the new `main` tip after a code landing.

## Use

```sh
tools/land.py WORKTREE --reason TEXT [--approved-by coordinator] [--restores PATH ...] [--full-gate]
```

`WORKTREE` is a clean worker worktree on a branch other than `main`. `--reason`
describes the change for the gate log. `--approved-by coordinator` lifts the
protected-path refusal and nothing else.

Additional flags support `checks/land.py` against a temporary remote:
`--cache`, `--main-worktree`, `--remote`, `--wait SECONDS` (wait for the landing
lock instead of refusing immediately), and command overrides
`--gate-command`, `--evidence-command`, `--links-command`, `--registry-command`,
`--affected-command` and `--full-gate-command` (each also reading its matching
`LAND_*_COMMAND` environment variable). Real landings use the defaults.

## Checks by risk

`tools/land.py` lists every path changed against `main` with `--no-renames`, so
moving a code file into `docs/` still counts as deleting code and takes the
code tier.

- **Documentation only.** Changes confined to `docs/**`, `README.md`,
  `AGENTS.md` and `.agents/skills/*/SKILL.md` run `tools/evidence.py validate`
  and `checks/docs-links.py` directly in the worker worktree and record gate
  label `docs-only`. Changes to the firmware manifest or its table in
  `docs/vendor-firmware/{sources.json,README.md}` also run
  `checks/vendor-firmware-sources.py --offline`. Changes to
  `docs/hardware/a733-facts.json` also run `checks/hw-facts.py`.
  Other Markdown files can be build inputs and take the code path.
- **Code or build changes.** The tool checks out the merged commit in a shared
  detached worktree (`~/.cache/sunstoneos/land-integration`) so the worker
  checkout cannot shift under the checks. It runs `checks/docs-links.py` first
  because renaming a heading in one file can break a link in an unchanged file.
  It then starts `tools/integration-gate.py TREE LABEL --reason TEXT --keep-going`
  alongside `checks/gate-inputs.py` (which stops the gate immediately if any
  check lacks a `GATE_RUNS`, `GATE_BOARD` or `GATE_WAIVED` declaration). The
  gate builds inside its [gate slot](validation.md#select-the-integration-gate-explicitly),
  logs to `~/.cache/sunstoneos/build/land-LABEL-gate.log`, and passes when it
  exits 0 with a `PASS selected` line and no `FAIL`, `SKIP`, `INCOMPLETE` or
  `INCONCLUSIVE` line in `summary.txt`. On refusal, `land.py` prints the failing
  verdict lines and the last 30 lines of the log.

## Integration evidence

Workers test the behavior they changed and hand off a committed branch without
merging `main` or running an early gate. The coordinator runs `tools/land.py`
to check the combined merge once.

If the lander exited while its gate kept running, wait for the final verdict.
Repeat the landing with `--resume-gate LABEL` for a passed selected gate.
The tool recomputes the selection and checks the checkout, commit, tree,
base, arguments and complete verdict. It runs the registry and link checks
again. If anything changed, omit the option for a fresh run.

### Optional early gate

When an early integration check informs design or debugging, pick a recent
landed `tip` from `~/.cache/sunstoneos/landings.jsonl` that is an ancestor of
both `main` and the worker branch, inspect the diff, and run the gate from the
clean checkout.

```sh
tip=$(git rev-parse HEAD)
git merge-base --is-ancestor "$base" main &&
  git merge-base --is-ancestor "$base" "$tip" &&
  git diff --stat "$base" "$tip"
test "$(git rev-parse HEAD)" = "$tip" &&
  ~/.cache/sunstoneos/venv/bin/python3 -B tools/integration-gate.py "$PWD" "$label" \
    --affected "$base..$tip" --reason "$reason"
```

Pass the tested commit and gate record to the coordinator so `land.py` can
reuse eligible results after merging.

### Eligibility and reuse

Every passing gate on a clean tree writes `gate-record.json` with the Git tree
ID, base commit and selected checks. Gates using an alternate `--build-root`
also register a locator under `~/.cache/sunstoneos/gate-records/`. A record is
usable for reuse only when all four conditions hold.

1. Its full `gate-record.json` matches its locator (if any) and its
   `summary.txt` carries a passing verdict.
2. Its scope covers the whole tree. That means either `scope: "affected"` from
   `--affected BASE..TIP`, or a landing gate recorded in `landings.jsonl` under
   the default build root whose landed commit has the recorded tree. A manual
   `--changed` or `--only` subset cannot qualify on its own.
3. Its `base` commit appears in `~/.cache/sunstoneos/landings.jsonl` and is
   still an ancestor of `main`.
4. Its Git tree object still exists in the repository.

Because every landed commit on `main` passed the gate, a usable record stands
for a pass of every check and the OS baseline (`sup`) on that recorded tree.
The OS baseline covers every path outside the documentation-only set.
For reuse, the firmware manifest, its table and the hardware facts count as
inputs even though they live under `docs/`.

At landing, `land.py` scans at most the 50 newest gate outputs, keeps usable
records, drops any record whose changed-path set against the merged tip is a
superset of another record's, and sends the remaining trees to
`checks/affected.py --comparisons` in one pass. That comparison reads only
dependencies. The gate resolves commands for selected checks. A check runs
again only when its inputs differ from every remaining usable tree, and the OS baseline builds
unless some usable tree matches the tip outside documentation.

- If no check remains and the baseline is covered, `land.py` runs
  `checks/gate-inputs.py` alone and records gate label `reused-<dir>`.
- Otherwise it runs the gate with `--changed` over the closest record's diff,
  `--record-base` set to the merged `main` commit and `--only` listing the
  remaining checks (an empty `--only` builds the baseline alone).
- With no usable record, it runs `--affected BASE..TIP`.

### Retrying a failed gate

A repair on the same branch and `main` base can reuse host checks from the
last failed gate. The repair must descend from the failed commit. It may
change test files under `checks/`, the virtual board under `platform/qemu-os/`,
top-level Python tools and prose. Product changes, protected paths, shared
gate helpers or different gate, registry or selection commands prevent reuse.

The gate records a check in `host-passes.json` only if every mode passed
without a gate build, bundle or fixture. The selector compares inputs on both
sides of the repair in a single batch. A deleted check still counts in
the comparison through its old inputs. The gate runs
the remaining checks and builds the OS baseline. This shortcut requires a
usable complete record. `reused-host.json` lists the checks it saved.

The landing report and the `validation` field in `landings.jsonl` sum gate
seconds, executed steps and host writes across attempts. They count reused
host checks, cached images and cached configurations separately. A step
repeats if its name appeared in an earlier attempt. The report also counts
how many repeated steps had passed before. The name alone cannot show
whether the inputs changed. Gate seconds exclude time spent editing or
waiting for a slot. The report flags missing measurements and keeps
cancelled writes separate from writes.

## Sequence

1. Refuse a dirty worktree or a worktree not on a work branch.
2. Acquire `~/.cache/sunstoneos/land.lock` (refuse immediately unless `--wait`
   is set) and hold it through push so `main` cannot move silently.
3. Fetch `origin` and require local `main` to contain `origin/main` with a clean
   `main` worktree.
4. Merge `main` into the work branch (`git merge --no-edit`). Stop on any
   unmerged path and leave conflict resolution to the worker.
5. Verify that `main` is an ancestor of `HEAD` and that the branch adds at
   least one commit.
6. Enforce `tools/land-protected.txt` (read from `main`) and check for
   unintended reverts. One `git log --raw` over `main`'s first-parent history
   catches any changed path whose merged blob matches an earlier `main`
   version. Deliberate reverts must pass `--restores PATH` for each such file.
7. Run the documentation or code checks above.
8. Confirm the worktree is still clean at the tested commit. If `main` moved
   during checks, loop from step 3 up to three attempts.
9. Fast-forward `main` with `git merge --ff-only` and push `origin main`. If
   the push fails, leave the fast-forward intact and report the error for manual
   push.
10. Append a JSON record (time, branch, tip, gate label, reason, approver) to
    `~/.cache/sunstoneos/landings.jsonl`. If `--full-gate` was requested on a
    code landing, start `tools/full-gate.py` in a detached session.

`tools/land.py` never deletes files, runs `git stash`, `git reset --hard` or
`git clean`, forces a push, or pipes `git merge`. Every refusal exits 1 with a
`REFUSED:` line.

## The landing queue

`tools/land-queue.py` serializes reviewed landings without ad hoc wait scripts.

```sh
tools/land-queue.py add WORKTREE SHA --reason TEXT [--restores PATH ...]
tools/land-queue.py status
```

`add` appends an entry to `~/.cache/sunstoneos/land-queue/queue.json` and
starts a detached runner holding `runner.lock` if none is active. The runner
lands queued entries in order using `land.py --approved-by coordinator` and
rechecks the queue before dropping the lock.

For each entry, the runner refuses if the `main` worktree has uncommitted
tracked changes, marks it `landed` immediately if `SHA` is already on `main`,
and refuses unless the worktree's `HEAD` is `SHA` or clean `land.py` merges of
`main` over `SHA`. A refused entry records the last eight lines of `land.py`
output and the runner continues to independent entries. `status` lists each
entry's ID, state (`queued`, `landing`, `landed` or `refused`), worktree, SHA,
note and the path of `runner.log`. Reading status leaves the queue untouched
and shows the last full-suite result when available. Test hooks read `SUNSTONE_CACHE`,
`LAND_QUEUE_MAIN` and `LAND_QUEUE_LAND_ARGS`.

## Evidence logs

`.gitattributes` configures `docs/evidence/*.jsonl` with `merge=union`. Because
logs are append-only, concurrent branches that add different records merge
cleanly. Resolve any conflicting status prose against the [evidence records](evidence.md)
and run `tools/evidence.py validate` on the merged tree.

## The gate slots

`tools/integration-gate.py` runs inside bounded host slots (`gate.lock.0` to
`gate.lock.N-1`). `tools/land.py` sets `SUNSTONE_GATE_PRIORITY=landing` so
landings take priority over waiting worker gates and may use reserved slot 0.
The full suite uses `gate-full.lock` separately. See
[gate slots and the timing lock](validation.md#gate-slots-and-the-timing-lock)
for core budgets and wall-time locks.

## Full suite on main

`tools/full-gate.py` runs `tools/integration-gate.py --full` in a detached
worktree (`~/.cache/sunstoneos/full-gate-tree`) at the `main` tip. Invoke it
directly or via `tools/land.py --full-gate` when a milestone or shared-dependency
risk needs full coverage beyond affected checks.

Only one full suite runs at a time (`full-gate.lock`). A concurrent request
exits 0 immediately without testing its tip, so rerun explicitly if needed
after the active run finishes. Results are written to
`~/.cache/sunstoneos/full-gate.txt` and appended to `full-gate.jsonl`. A
failure lists the failing steps and the commit range `LAST_PASS..TIP`
containing the regression.

## Protected paths

`tools/land-protected.txt` (read from `main`) lists path globs that require
`--approved-by coordinator`. `*` matches within one component and `**` crosses
components. Protected groups cover five areas.

- board execution, image preparation, USB access and power tools, and normal-return
  host tooling;
- default-kernel scheduler and port patches;
- every clock, voltage, PMIC, power-domain, performance-mode, GPU/NPU startup
  and DRAM frequency source;
- storage write drivers, write-fence bounds and card-update planning tools
  (higher-level filesystem and SD-owner code above the fence is excluded);
- OS admission tables, `tools/sunstone_abi.py`, the landing tools and the gate
  selection code (`tools/integration-gate.py`, `checks/affected.py`,
  `checks/check-index.py`, `checks/gate-inputs.py`) so a branch cannot weaken
  its own verification.

Add any new clock, voltage or storage-write file to `tools/land-protected.txt`
in the same commit.

## Open work: landing time

- **Skip unchanged image consumers.** A shared build input can trigger image
  checks even when the linked ELF bytes are identical. Skipping such a check
  requires matching image bytes plus all other declared inputs.
- **Coordinate full-suite contention.** The full suite holds its own lock but
  competes for CPU and disk with affected gates. Check the last result with
  `land-queue.py status` before starting another run.

## Check

`checks/land.py --output DIR` tests `land.py`, `land-queue.py`, `full-gate.py`,
gate-slot priority and union merges of evidence logs against a temporary bare
origin, covering affected mode, record reuse, partial reruns, concurrent
landings, documentation-only landings, `--full-gate`, moving `main`, protected
paths, revert detection and every refusal path.
