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

- **Probe or diagnostic:** its author checks it once and runs it.
- **Feature:** one reviewer and a host test.
- **Voltage, power-domain or storage-write change:** before coding, a short
  design with measurable budgets goes to a design panel of three reviewers, for
  simplicity, hardware performance and correctness. The same three review the
  code. Measure before and after; an unexplained regression blocks the merge.

Build and run the checks your change affects
([docs/validation.md](docs/validation.md)). Test behaviour by running the code:
extend the subsystem's existing test before writing a new one, and add no build
option, image or check script for a single fix. A new check does not match C
source with regular expressions or mutate it as text. Do not run the
affected gate after each commit. Keep dependent fixes together until the
capability is ready to validate. Split a landing when part is useful on its
own or later work depends on its result. Assign one owner to validate the
combined change at landing.

If the worker needs an early pass, pin the `main` revision integrated into the
branch as `base`. Inspect `git diff --stat "$base" HEAD` before running
`checks/affected.py "$base..HEAD"`. If a narrow change selects many images,
trace the shared input or an overly broad dependency declaration. Keep all
required checks. Run the affected gate once on the clean tip with the same
range and hand off the revision and record. The
[landing tool](docs/landing.md#the-gate-runs-once) determines which results
still apply from the inputs of each check. A full suite requires an explicit
milestone or shared-dependency reason. Use `tools/land.py --full-gate` to
request it. Driver and fixture authors follow
[completion and timing validation](docs/driver-validation.md).

## Host builds and SSD writes

- Reuse the task's worktree and one build directory per compatible image
  configuration under `~/.cache/sunstoneos/build/`. Configure with
  `tools/configure.py` and iterate with `cmake --build BUILD --target TARGET`.
  Keep separate directories for incompatible toolchains or concurrent writers.
- Let the [gate](docs/validation.md#select-the-integration-gate-explicitly)
  own its persistent checkouts and incremental builds. Each run needs a fresh
  evidence label. Keep worker builds out of the gate's slots. Let the gate
  manage temporary files in RAM and respect the host tools' space checks.
- When a check fails, isolate its failing case with the recorded inputs.
  Run that case as you fix it. Check existing verdicts before launching
  another batch so a known failure does not recur across branches.
- When changing a generator or build recipe, check what an unchanged input
  would rebuild. Preserve timestamps on identical outputs. If a small change
  triggers a broad rebuild, trace the dependency or rewrite before repeating
  it across images. Deleting generated files after each run wastes the next
  run's incremental build.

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

- Give independent writers separate worktrees, builds and evidence paths.
  Assign each file to one writer. Check for overlap in shared headers,
  build recipes and the images that workers would validate. Coordinate
  shared changes before launching dependent builds. Size parallel work by
  the coordinator's integration capacity and the host's measured build load.
- For a read-only review, supply the revision, diff and existing evidence.
  Use `git show` for a comparison that needs no checkout. Give shared builds
  one producer and pass immutable artifacts to consumers by path and hash.
- Each assignment names a usable device outcome, the fixed baseline image and
  input, the unresolved question, owned files and the complete deliverable.
  Agree on shared interfaces before parallel implementation. Keep a candidate
  fixed while diagnosing a physical failure; change one variable per run.
- Before freezing a package, exercise its complete nominal host flow. Report
  implemented, software-tested and physically working scope explicitly; counts
  of checks, commits or staged images are not device capability milestones.
- Give implementation to one agent and review to another, each with concise
  task-specific context.
- Before assigning a missing function, confirm in the current code that it is
  missing. The code decides when a document contradicts it.
- Keep handoffs concise: changed behaviour, inputs, result and remaining gap.
- Find guidance and cached sources through
  [the reference index](docs/reference-index.md), and search cached manual text
  before opening a PDF or browsing. Record the URL, revision, section and hash
  of a newly cached reference. Read instructions once; later, read only the
  relevant heading or symbol. After context recovery, read the objective and
  recent Git changes. Never substitute a cached conclusion for live board state.
- Discover paths with one scoped `git ls-files` search. Summarize large output,
  and print named fields from large JSON files. After a failed command, find its
  cause and resume only the failed steps.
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
- All board access goes through the queue: workers submit frozen images with
  `tools/board.py` and never open a USB device. Identify the target before any
  device command, and open no other board. The runner holds the per-port lock
  (`tools/usb-access.py:board_lock`) during every device operation.
- Before a board run of a subsystem, derive its complete sequence from the
  vendor reference (vendor source and binaries, upstream Linux, TF-A, manuals)
  and diff SunstoneOS against it, including checks the reference lacks. A run
  tests a prediction from that diff and changes one variable against a
  known-good image and input. State the prediction in the submission's
  hypothesis before the run; the evidence record carries it with the result. Never guess one power cycle at a time.
- Make every failure observable. A bench run, which the runner ends with
  `reboot usb` or at its own time limit, runs under the host-armed WDT0
  watchdog, and the image records progress in RTC breadcrumbs that survive its reset
  ([include/sunstone_crumb.h](include/sunstone_crumb.h), decoded by
  `tools/a733-crumbs.py`). Run development images with `tools/dev-run.py`.
  The [board runner and run queue](docs/board-runner.md) provide fresh-FEL
  preparation, bounded recovery and frozen submissions. Native diagnostics use
  the [probe contract](docs/board-probe-contract.md); `board.py check`
  validates their marker, inputs and result layout without USB.
- Start with identity queries and RAM-only execution. Write paths may be
  implemented and host-checked at any time; the OS refuses card writes outside
  its write fence ([include/a733_storage_fence.h](include/a733_storage_fence.h)):
  the card's FAT32 partition at or after sector 139264, and one boot slot while
  a slot update holds it open. Physical writes follow section 4 of
  [docs/goal.md](docs/goal.md) and leave the rest of both microSD cards intact:
  - boot area (boot0, TOC1 and the stage-2 slots): only through the
    backup-first update path with slot fallback, after a host backup of the card;
  - a microSD data partition: once a host backup of that card exists and the
    image confines its writes to that partition;
  - an NVMe device: only one the user designates as scratch storage.
- Stop device communication at the first transport failure or disappearance.
  Do not retry a failed run automatically, loop resets or reconnections, or
  release a live run's lock because an observation timeout elapsed.
- For explicit host cancellation or shutdown, use `tools/board.py stop PORT
  --reason TEXT`. It retires verified host workers while preserving pause and
  quarantine; it does not establish hardware recovery.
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

## Build and submit tools

- Follow [the host build rules](#host-builds-and-ssd-writes) and submit with
  `tools/board.py submit --wait`. Do not write configure, packaging
  or submit scripts under `~/.cache/sunstoneos/build/`; when a tool lacks an option
  you need, add it to the tool.

## Git and files

- Never use `rm`. Move discarded files into
  `~/.cache/sunstoneos/trash/<descriptive-name>/`, or delete generated files
  with `tools/clean-generated.py`.
  Its `worktrees` mode reports merged, clean, unused checkouts by default;
  `--apply` removes only eligible worktrees through Git and keeps their branches.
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
