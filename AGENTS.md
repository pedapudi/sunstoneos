# Working rules

[Project goals](docs/goal.md) define completion. Start with the relevant [handoff](docs/handoff.md)
section and [reference index](docs/reference-index.md). Check recent commits and confirm behavior in
code. Search cached references first. Check live board state through the runner. Old worker briefs and
run logs cannot grant permission.

## Implementation

Build a general FreeRTOS system covering [usable onboard hardware](docs/hardware.md). Keep external
applications in their own repositories against the [application kit](docs/designs/app-abi.md). Respect
the [layer boundaries](docs/layering-audit.md). CPU fallback cannot qualify an accelerator. Linux can
supply driver source and references. Keep it out of the runtime. Reuse adequate open-source components
and defer replacing opaque tools until functionality and performance warrant it.

Preserve legal notices. Record use, URL, revision, SHA-256, license, source availability and execution
location in [source records](docs/sources.md). Keep downloads, binaries, disassembly, private data and
raw logs out of Git. For [binary research](docs/vendor-firmware/README.md), track original descriptions,
file hashes and offsets in `docs/vendor-firmware/data/`. Exclude copied proprietary code, verbatim
disassembly and extracted logs.

Treat review findings as candidates. Fix the cause with the smallest change that preserves the required
behavior. Before adding a tool, rule or recurring check, identify the gap in what exists. Retire the
superseded path once the replacement covers it.

Prefer a complete device path. Add abstractions for a current consumer, shared resource or correctness
need. Specify resource ownership, buffer lifetime and recovery. Preserve ordering, cache coherence and
[device completion](docs/driver-validation.md). A timeout cannot establish that a device stopped. Contain
any possible writer and retain its reachable memory until safe release.

Use [performance defaults](docs/performance-architecture.md) where appropriate. Use
[High](docs/performance-modes.md) by default on supported chips at the reviewed frequency and voltage for
their speed bin. Keep the Low power mode available on request, gate idle clocks and let thermal
protection override both modes.

## Review gate and validation

Choose [checks by changed behavior](docs/validation.md#match-coverage-to-the-change). Test C behavior
through execution. Matching or mutating source text cannot prove it. Reuse matching evidence. Add
regression coverage where a failure could recur undetected. Measure performance when a requirement or
credible risk depends on it. Investigate unexplained regressions before integration.

Review routine changes yourself. Get independent review for substantive changes to interfaces, shared
state or failure handling. Use multiple reviewers when they cover distinct risks. Before changing power
sequencing, persistent write safety, boot, recovery, thermal shutdown or comparable safeguards, identify
the hazard, safe bounds and recovery path. Have an independent reviewer examine the design before coding
and the implementation before physical use or integration. These rules include diagnostics. Keep [landing
approvals](tools/land-protected.txt) and [board
authorization](docs/board-runner.md#source-revisions-for-a-queued-run) separate.

## Hardware access

Use the [device](.agents/skills/sunstone-a733-device/SKILL.md),
[multicore](.agents/skills/sunstone-a733-multicore/SKILL.md) or
[board](.agents/skills/sunstone-a733-board/SKILL.md) skill for the task. The coordinator controls
physical runs. Workers may submit approved frozen jobs. Only the [runner](docs/board-runner.md) accesses
the boards over USB. Keep per-port identity and locking, frozen inputs, launch admission, watchdog
protection and bounded recovery.

Start with identity checks and RAM-only execution. Check changed sequences against primary sources.
Exercise changed packages offline with `tools/board.py check` before submission. Submit the reference and
expected observation once. Continue independent work while jobs run. Preserve the first failure. Stop
communication on transport failure or disappearance. Respect quarantine and verify recovery before reuse.
Never issue `USBDEVFS_RESET` or release a live lock on an observation timeout. Only the coordinator stops
a run through `board.py stop`. Cancellation does not clear quarantine. A cached USB descriptor cannot
prove recovery. Retry a failed launch only after a correction or with a narrower diagnostic justified by
new evidence. Schedule the riskiest tests last. Skip tests whose normal completion needs physical
recovery when nobody can provide it. Request a reconnect once, naming the port and physical action.
Record pending recovery in the handoff. A normal return cannot demonstrate fault recovery.

Follow [card-specific permissions](docs/goal.md#preserve-recovery-and-storage) and [boot
recovery](docs/boot-slots.md#install-update-and-rollback). Permission to erase one card never transfers
to another card on the same port. Preserve data by default. Keep write fences, required backups and boot
fallback. Write to NVMe only on designated scratch media. Neither current board has eMMC or UFS. Leave
both probes disabled. Never send keyboard events to the owner's desktop.

## Host builds and SSD writes

Use [incremental builds](docs/build.md) and [focused
checks](docs/validation.md#find-the-checks-that-cover-a-change). Give each file one writer. Isolate
concurrent builds and their outputs. Reuse clean worktrees and compatible builds. Let tools discard their
own temporary outputs. Keep unique inputs, recovery files and failure evidence. Use the
[cleanup tool](tools/clean-generated.py) with a preview for shared caches and worktrees.
Preserve uncertain files and unmerged work.

## Landing and handoff

Reserve the main checkout for integration. Work on a branch. Protect other contributors' edits. Use a
temporary commit to set work aside. Avoid bare stashes in the shared repository. Never pipe a merge.
Check for unresolved files and conflict markers before committing. Workers leave merges and
pushes to the coordinator. Reviewers can use a commit and its evidence without a checkout.
Run an early integration gate only when it answers an open engineering question.
Give the coordinator the revision, checks, evidence and remaining gaps. The coordinator
[integrates the combined change](docs/landing.md#integration-evidence) once and pushes only verified
`main` to `origin`. Keep outgoing scans. Add no vendor attribution tags, generated-by notices or
assistant co-author lines.

Use the writing skill. Keep register facts and invariants beside the code. Use designs for decisions
that span files. Keep designs and status current. Remove stale descriptions. Exclude network
identifiers and private observations from published evidence. Keep [run records](docs/evidence.md)
separate from current support claims. Distinguish implementation, host checks, physical operation and
qualification. Update only the status, issue or handoff facts that changed.
