# Working rules

The accepted objective is [docs/goal.md](docs/goal.md). Read the current
[handoff](docs/handoff.md) before continuing. The
[hardware matrix](docs/hardware.md) defines the support inventory independently
of application requirements. Project issues hold work scope and dependencies.

## Task-specific hardware skills

Read the relevant skill from your own worktree when taking an assignment. Give
each worker the skill's path, its worktree, its files and the evidence gap.

| Assignment | Skill |
| --- | --- |
| Physical access, boot preparation, board runs or recovery | [A733 board operations](.agents/skills/sunstone-a733-board/SKILL.md) |
| Secondary CPU startup, GIC, coherence or SMP diagnosis | [A733 multicore bring-up](.agents/skills/sunstone-a733-multicore/SKILL.md) |
| Native peripheral integration, source adaptation, launch/capture or focused validation | [A733 device integration](.agents/skills/sunstone-a733-device/SKILL.md) |

Skills hold reusable decisions and known failure mechanisms; current state
belongs in the handoff and the hardware matrix.

## Implementation

- FreeRTOS is the runtime OS. Linux is a source and development reference only.
- Reuse open-source drivers and libraries, including upstream Linux drivers,
  by adapting their OS interfaces to FreeRTOS. Replace a source-available
  component only for a demonstrated incompatibility or unmet requirement.
- Document each piece of third-party software: use, provenance, execution
  location, source availability and license. Replacing opaque firmware and
  development tools waits until hardware functionality and performance tuning
  are complete; driver integration needed for FreeRTOS operation does not wait.
- Run every hardware block at the highest operating point the vendor uses for
  the chip's speed bin, with the vendor's voltage. Lower clocks are optional
  modes for power saving or thermal limits and never the default or a cap.
- Complete onboard hardware support and local application execution are separate
  completion requirements. A CPU fallback does not satisfy accelerator support.
- Keep downloaded sources, models, firmware blobs, builds, raw logs and full
  disassembly outside tracked source. Record each one's URL, revision, SHA-256
  and license in [the vendor firmware sources](docs/vendor-firmware/README.md)
  or the component's sources record, so another developer can fetch the bytes.
- Track facts derived from vendor binaries under `docs/vendor-firmware/data/`:
  function, register-access, message-ID and table inventories, with the
  binary's SHA-256 and offsets, and behaviour described in your own words.
  Commit no vendor code, verbatim disassembly or extracted log text.
- Preserve third-party license notices. Use the writing skill for all prose.

## Layering

<!-- Mimus is an external application example in this layering rule. -->
SunstoneOS is a general operating system. Applications, such as the mimus
speech recognizer, live in their own repositories and build against the
SunstoneOS application kit: [include/sunstone_app.h](include/sunstone_app.h)
and [docs/designs/app-abi.md](docs/designs/app-abi.md). Add no
application-specific code to the OS. [docs/layering-audit.md](docs/layering-audit.md)
defines the layers and lists the remaining defects.

## Scope and simplicity

- Full board hardware coverage is required independently of applications. Distinguish
  usable board functions from unconnected SoC interfaces and optional
  application features, with physical evidence for the distinction.
- Prefer a complete native device path to more isolated components. Add an
  abstraction only for a current consumer, a shared-resource conflict or a
  correctness requirement, and state what fails without it.
- Keep DMA ownership, cache coherence, shared power and clock coordination,
  bounded failure handling and storage preservation. Consolidate duplicate
  mechanisms without removing these requirements.
- Defer optional frameworks, and native replacements for adequate development
  tools, until a stated need exists.
- Follow [docs/performance-architecture.md](docs/performance-architecture.md):
  interrupts instead of tick polling where interrupts exist, single-copy data
  paths, the weakest correct barrier, and validation once when a resource is
  opened. Mark protocol features that no board use needs as optional.

## Review gate and validation

The review a change needs depends on what it touches:

- **Probe or diagnostic:** its author reviews and runs it.
- **Feature:** one reviewer and a host test.
- **Voltage, power-domain or storage-write change:** before coding, a short
  design with measurable budgets goes to a design panel of three reviewers, for
  simplicity, hardware performance and correctness. The same three review the
  code. Measure before and after; an unexplained regression blocks the merge.

Choose [validation](docs/validation.md) that can establish the claim, including
[completion and timing tests](docs/driver-validation.md) for drivers and
fixtures. Exercise the code. Extend existing tests where they fit. Avoid a
new image, build option or check script for a single fix. Do not test C
behavior by matching or mutating source text.

The coordinator owns [integration at landing](docs/landing.md#integration-evidence).
Workers report what they tested and what remains uncertain. A commit or
handoff alone requires no extra gate.

## Host builds and SSD writes

- Configure manual builds with `tools/configure.py SRC BUILD [cmake args]`
  under `~/.cache/sunstoneos/build/`. For ordinary edits, use
  `cmake --build BUILD --target TARGET` in the same compatible directory.
  Isolate concurrent writers, incompatible configurations and clean builds.
  For a [one-off ELF](docs/os-image.md#build-an-os-image), use
  `tools/configure.py --once SRC PATH/TARGET.elf -D...` to release the build
  tree on exit. Keep the ELF until the board runner freezes it at submission.
- The [gate](docs/validation.md#select-the-integration-gate-explicitly) owns
  its build slots and temporary storage. Give each run a fresh evidence
  label. Leave space checks and scratch allocation to the tools.
- Run individual host checks with
  `checks/check-index.py --check NAME.py --run --output NEW_DIRECTORY`.
  It uses RAM when available and saves compact results. Create one-off
  fixtures in a temporary directory that closes and cleans up on exit.
- Retire dated experiment outputs at handoff after preserving unique
  inputs, results and recovery files. Keep reusable build slots.
  Link to the [evidence record](docs/evidence.md). For a new frozen
  snapshot, [reuse identical inputs](docs/validation.md#reuse-valid-evidence).
  Keep build trees and installed toolchains outside the evidence directory.
- Extend the maintained build, packaging and submission tools when an option
  is missing. Keep ad hoc scripts out of the build cache.
- Trace unexpected rebuilds to their inputs. Fix generators that rewrite
  identical files and dependency declarations that select unrelated work.
  Preserve timestamps on unchanged outputs. Share required logs, captures
  and backups by path and revision.

## Documents and evidence

Design and status documents describe the current state only: what is
implemented and how, interfaces, invariants, qualified figures with a pointer
to their record, limitations and open work. A driver's register facts,
invariants and concurrency rules belong in comments beside the code that relies
on them; a document covers what no single source file shows and does not
restate the code. When code is deleted, delete or correct every document that
describes it. A board run's prediction and result
go in an evidence record in `docs/evidence/` ([the record format](docs/evidence.md)),
never in a design or status document: queue entry ID, image, conditions,
prediction, measurement and conclusion, one record per run. Add it with
`tools/evidence.py add` and check it with `tools/evidence.py validate`. When a
result changes a design, edit the design to the new state and delete the
superseded text. Keep no chronology, rejected attempt or "before" description
in a design or status document.

## Parallel work and tool use

- Isolate writers in separate worktrees with their own mutable outputs.
  Assign each file to one writer per branch and coordinate shared interfaces.
  Plan concurrent builds around measured host load and integration capacity.
  For independent designs, agree on the question and how to compare results.
- Give reviewers the revision and evidence. Use `git show` or `git diff`
  when the review needs no checkout. Share immutable builds by path and hash
  when useful. Independent verification can require fresh builds.
- For device work, name the intended outcome, known baseline image and input,
  files in scope and remaining uncertainty. See [hardware access](#hardware-access)
  for physical experiments.
- Before freezing a package, exercise its complete nominal host flow. Report
  implemented, software-tested and physically working scope explicitly; counts
  of checks, commits or staged images are not device capability milestones.
- Assign implementation and independent review to different people or agents.
  Give each participant the context needed for their assignment.
- Before assigning a missing function, confirm in the current code that it is
  missing. The code decides when a document contradicts it.
- Keep handoffs concise: changed behaviour, inputs, result and remaining gap.
- Find guidance and cached sources through
  [the reference index](docs/reference-index.md), and search cached manual text
  before opening a PDF or browsing. Record the URL, revision, section and hash
  of a newly cached reference. After context recovery, read the objective
  and recent Git changes. Use the runner for live board state.
- Scope searches to the question. Summarize large outputs and cite the
  source. After a failure, diagnose the cause and check which results hold.
- Invoke tools by their configured paths: `ld.lld` needs its name and Python its
  virtualenv path. Give CMake the compiler and every dependency path on the
  first configuration; changing the compiler in an existing cache can clear
  them. After a failed configuration, preserve the diagnostic, correct its
  cause and reuse the directory if compatible. Start fresh when the cache
  cannot be trusted or clean configuration is itself under test.

## Hardware access

- Neither A733 board has populated eMMC or UFS; do not probe these devices.
  Keep the failed UFS probe disabled until its failure and recovery path are
  resolved. Do not make USB power automation a prerequisite for other work.
- The coordinator controls physical runs. Workers may submit approved jobs
  through `tools/board.py check` and `tools/board.py submit --wait`. The queue
  freezes the image and inputs. Workers never open USB. Only the runner
  operates the selected board, verifying its identity and holding the per-port
  lock (`tools/usb-access.py:board_lock`) during every device operation.
- Before a board run of a subsystem, derive its complete sequence from the
  vendor reference (vendor source and binaries, upstream Linux, TF-A, manuals)
  and diff SunstoneOS against it, including checks the reference lacks. A run
  tests a prediction from that diff and changes one variable against a
  known-good image and input. State the prediction in the submission's
  hypothesis before the run; the evidence record carries it with the result. Never guess one power cycle at a time.
- Make every failure observable. A bench run, which the runner ends with
  `reboot usb` or at its own time limit, runs under the host-armed WDT0
  watchdog. In OS images, EL3 records entry and stop in RTC LAST and FAULT
  records the first failure. Standalone probes can also record stage progress.
  Decode [RTC breadcrumbs](include/sunstone_crumb.h) with `tools/a733-crumbs.py`.
  The [board runner and run queue](docs/board-runner.md) provide fresh-FEL
  preparation, bounded recovery and frozen submissions. Native diagnostics use
  the [probe contract](docs/board-probe-contract.md); `board.py check`
  validates their marker, inputs and result layout without USB.
- Start with identity queries and RAM-only execution. Write paths may be
  implemented and host-checked at any time; the OS refuses card writes outside
  its write fence ([include/a733_storage_fence.h](include/a733_storage_fence.h)):
  the card's FAT32 partition at or after sector 139264, and one boot slot while
  a slot update holds it open. Physical writes follow section 4 of
  [docs/goal.md](docs/goal.md). Preserve cards unless the owner has
  explicitly released the specific medium for erasure.
  - For a released scratch card such as the replacement on 3-1, use
    [bounded captures](docs/boot-slots.md#owner-released-scratch-cards)
    for boot recovery. No full-card copy is needed.
  - For other cards, keep a verified host backup before writing.
  - Keep the partition fence, card identity checks, verified boot extents,
    fallback slot and FEL recovery gate in either case.
  - Write only to NVMe devices the user designates as scratch storage.
- Stop device communication at the first transport failure or disappearance.
  Do not retry a failed run automatically, loop resets or reconnections, or
  release a live run's lock because an observation timeout elapsed.
- For explicit host cancellation or shutdown, use `tools/board.py stop PORT
  --reason TEXT`. It pauses the port, retires verified host workers and can
  send `reboot usb` to a serving OS. Check the recorded board result.
  Cancellation alone leaves any quarantine in force.
- A cached USB ROM descriptor does not prove ROM execution. Respect the
  failed-instance record that `tools/usb-access.py` enforces.
- Request a reconnect once, at the top of [docs/handoff.md](docs/handoff.md),
  naming the port and the physical action, and continue other work. Within a
  connection window, the run most likely to lose the board runs last. Without
  physical recovery, exclude runs whose normal completion requires power
  removal. A normal return does not prove recovery from a fault.
- Do not send keyboard events into the user's desktop. Record missing
  peripherals as qualification blockers. Source inspection and emulation are
  not physical qualification.

## Git and files

- Never use `rm`. Move discarded files into
  `~/.cache/sunstoneos/trash/<descriptive-name>/`, or delete generated files
  with `tools/clean-generated.py`.
- Reuse an idle, clean worktree on a fresh branch once its previous work
  has merged. To retire one, preview `tools/clean-generated.py worktrees NAME`
  for `~/git/sunstoneos-worktrees/NAME` or use `codex/NAME` for
  `~/.codex/worktrees/NAME/sunstoneos`. Omit names to preview all.
  Add `--apply` to remove eligible checkouts through Git. Keep their
  branches and unlink the reported paths from chat if attached. Within six
  hours of activity, use `--recent` only for named trees after confirming
  the worker has finished. Bulk cleanup always protects recent work.
- Work on your own branch and preserve other workers' changes. Never pipe
  `git merge`; before committing, check for unmerged paths and conflict markers.
  Never use bare `git stash`; set work aside in a temporary commit.
- Add no generated-by notices, vendor attribution tags or assistant co-author
  lines to project files, commits or pull requests.
- Only the coordinator pushes, and only `main` to `origin` after an
  integration passes its builds and checks. Workers do not push. The pre-push
  hook `tools/git-hooks/pre-push` scans outgoing commits for credentials and
  session scratch paths.

## Evidence and completion

The hardware matrix, the handoff, the evidence records, the validation policy
and the test queue are the status record. Update those records; keep no second
status summary.
Keep raw logs in the local cache; the evidence record points to them.
No driver is qualified because it compiles. Completion requires the entire
accepted objective; label intermediate milestones as such.
