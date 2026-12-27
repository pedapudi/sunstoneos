# Select checks by changed behavior

Driver and fixture authors follow [driver completion and timing rules](driver-validation.md).
Board runs go into [evidence records](evidence.md), and the coordinator handles
[integration at landing](landing.md#integration-evidence). Choose tests that
can expose the failure modes behind each engineering claim, recording inputs,
conditions, results and remaining uncertainty.

## Select the integration gate explicitly

[`tools/integration-gate.py`](../tools/integration-gate.py) runs explicitly
selected central targets, OS variants and regression checks without touching
hardware. Every call requires `--reason TEXT` and at least one selection flag
(`--target`, `--variant`, `--check`, `--affected`, `--changed` or `--full`).

```sh
python3 tools/integration-gate.py "$PWD" pmic-ownership \
  --reason 'PMIC adapter ownership changed; check the provider boundaries' \
  --check pmic-tree --check power-domains-tree
```

- **External applications.** Select external checkouts via repeatable
  `--application PATH` or semicolon-separated `SUNSTONE_EXTERNAL_APPLICATIONS`.
  Each checkout declares its name, target and checks in `sunstoneos/gate.json`
  and builds in its own directory. OS-core builds and OS variants clear
  external selectors.
- **Affected selection.** Inspect selection without building via
  `checks/affected.py "$base..$tip"` (using the project virtualenv). Selection
  compares both endpoints against the check index, covering deleted and renamed
  files and always including the OS baseline (`sup`). Add a literal
  `CHECK_INPUTS = [...]` to a check when dynamic paths defeat textual
  inference.
- **Full suite.** `--full` (or `tools/full-gate.py` / `tools/land.py --full-gate`)
  runs all central targets, baseline variant `sup`, all gate-supplied image
  checks and every pure-host check. Hook fixtures default to `HEAD^..HEAD`
  (or `--affected` / `--changed` when passed, recorded in `hook-scope.json`).
  Optional GPU-linear, mSBC, Cortex-A76 and CPU-clock builds are configured
  directly with `tools/configure.py` when changed.
- **Clean commits and slot builds.** The gate refuses a dirty checkout (exit 2),
  checks out `HEAD` into a detached slot tree (`~/.cache/sunstoneos/gate-trees/slotN`,
  or `full` for `--full`) and reuses incremental slot builds (`gate-central-slotN`,
  `gate-os-VARIANT-slotN`, `gate-img-IMAGE-slotN`, `gate-APPLICATION-slotN`).
  Output lands in `~/.cache/sunstoneos/build/gate-LABEL` (or under `--build-root`),
  recording `summary.txt` (including `/proc/self/io` `write_bytes` and
  `cancelled_write_bytes`), `timing.txt` and `disk-peak.json`.
- **Power bundles and interrupt audit.** CPU rail power bundles build once per
  variant in RAM, keeping receipts (`bundle-NAME-build.json`) on pass and full
  trees on failure. `checks/irq-general-regs.py` runs up to three parallel
  workers after checking relocations and reuses proofs when only unobservable
  revision stamp words changed.
- **No automatic retries.** Diagnose timeouts and failures directly. Use
  `--trials N` for declared soak repeatability samples.

### Checks that need a built image

Every non-pure-host check declares its gate handling near the top of the file
for [`checks/check-index.py`](../checks/check-index.py) and
[`checks/gate-inputs.py`](../checks/gate-inputs.py).

- **Supplied (`GATE_RUNS`).** Argument lists using `{output}`, `{cache}/...`,
  `{elf:NAME}`, `{build:NAME}` (from `VARIANTS` or [`tools/gate_images.py`](../tools/gate_images.py))
  and `{fixture:NAME}` (such as `npu-graphs` via [`tools/npu-graph-build.py`](../tools/npu-graph-build.py)).
  Checks share one build of each requested image. Within a slot, an exact
  repeat can reuse the complete build. After edits to existing compiler inputs,
  check scripts or Markdown under `docs/`, the gate runs `cmake --build` on
  the requested targets. CMake follows compiler depfiles and configure
  dependencies, including checks that supply model code or run at configure
  time. Other changes rerun the configure command first. Recipes that read
  mutable artifacts under `{cache}/build/` always configure to verify them.
  A new commit alone leaves the link revision intact.
- **Board (`GATE_BOARD`).** Reported as `BOARD` without refusing.
- **Waived (`GATE_WAIVED = 'category | reason'`).** Recorded in `waived.txt`,
  naming the missing input.
- **Unsupplied.** Refuses the gate before building (exit 2). Every
  image-executing check uses `harness.machine()` for the maximal core needed by
  atomics.

### The gate yields the disk to board runs

Gates and landings run at `nice +10` in the idle I/O class so the
[board runner](board-runner.md#board-runs-keep-their-timing-while-the-gate-runs)
keeps steady timing (`checks/host-priority.py`). Use `harness.copy_image` for
sparse copies and [`fsck_partition(image, first, sectors)`](../checks/fat_fixture.py)
for in-memory `fsck.fat -n` checks on 512-byte sector ranges.

### Temporary files and retained evidence

Each step uses RAM under `/dev/shm/sunstoneos-gate-LABEL-*/`. The gate
keeps the command, verdict, log and timing for each step. It records the
revision and hashes the OS images that built successfully. Landing reuse
reads the gate summary and receipt. It never needs a copy of the build tree.

- **Routine runs** (`--full`, `--affected` or `--changed`, including landings)
  discard passing check directories in RAM. They keep failed and inconclusive
  check output and failed power bundles. The next gate can overwrite the
  shared build slot. Save any unique inputs before reusing it.
- **Focused runs** and `tools/integration-gate.py --keep-step-output` retain passing
  results and logs, plus snapshots of shared builds involved in a failure.
  Inspect `evidence/kept-builds/kept.json` for the archive and rerun command.
  Extract into a separate directory. Use this mode when the exact failed
  build matters. Warnings retain diagnostic records in either mode.
- **Cleanup** starts with a dry run of `tools/clean-generated.py stale-builds DAYS`.
  It preserves gate summaries, reusable slots and known references. Review
  scripts, model artifacts and runtime library dependencies before adding `--apply`.
  Build and trash cleanup skip external Git worktree pointers. Save unique measurements in the
  [evidence record](evidence.md) and keep recovery files under
  `~/.cache/sunstoneos/checkpoints/` outside the build tree.

### The gate keeps its temporary files off /tmp

[`tools/host_space.py`](../tools/host_space.py) redirects default `TMPDIR`/`TMP`/`TEMP`
to disk under the build root (refusing `/tmp`, `/var/tmp` and `/dev/shm` as
bases) and blocks gate or landing startup if free bytes or inodes fall below
twice the largest of the last ten `disk-peak.json` runs (minimum 5 GiB and
100,000 inodes on the build root, plus 2 GiB and 20,000 inodes on `/tmp`).
Sandbox fixtures set `SUNSTONE_HOST_SPACE=off` (`checks/host-space.py`).

### Failure handling, parallelism and prose checks

Every gate runs in keep-going mode by default (writing `PASS`, `WARN`, `FAIL`,
`SKIP` or `INCONCLUSIVE` to `summary.txt` and exiting 1 if any step fails or is
skipped). `--fail-fast` runs sequentially and stops at the first failure.

- **Build and check scheduling.** Builds complete before checks, running up to
  three image builds concurrently (`image_builds` in [`tools/gate-slots.json`](../tools/gate-slots.json),
  cutting 21 builds from 168 s to 72 s within 1.0 GB peak). Parallel checks
  start `qemu-os-boot.py` and `scheduler-control-linked.py` first, then order
  by worker cost and recent `timing.txt` duration. `--jobs` sets worker and
  `-j` limits (full gate defaults to 8 workers and `-j 12`).
- **Resource guards.** New steps wait while `MemAvailable` is below
  `--min-available-gb` (default 32 GiB), and wall-time steps also wait while
  1-minute load average is at or above `--max-load` (default core count,
  bounding `--memory-wait` at 3600 s and `--check-timeout` at 3600 s).
- **Environment and prose warnings.** Checks run with `stdin=/dev/null`,
  `PYTHONDONTWRITEBYTECODE=1`, `SUNSTONEOS_DIR`, LLVM 21 first on `PATH` and
  `DEBUGINFOD_URLS` cleared (`environment.txt`). `PROSE_CHECKS` (`docs-links.py`)
  emit `WARN` unless `--strict-docs` is set. Pure-host checks that mention USB
  text without opening hardware (`board-runner.py`, `usb-disconnect.py`,
  `usb-access-discover.py`) appear in `HOST_ONLY`.

### Scheduler QEMU models: wake latency is a critical path

Under single-threaded TCG (`-icount shift=0,sleep=off`), spinning vCPUs advance
shared virtual ticks and distort raw tick latency across interleavings.
`checks/scheduler-control-linked.py` instead measures each wake's instruction
critical path (owner core 0 plus victim core outside its spin loop) via TCG
plugin `tools/qemu-critical-path.c` reading `TPIDR_EL1` at marker functions
`ymark_isr_N` and `ymark_srv_N`. At 1 ns/instruction, the 200 µs bound equals 200,000 instructions. Across 132
loaded runs, worst critical paths were 41,924 in yield and 17,022 in storm, and
`yield-wake-path-regression` crossed the bound at 217,260.

### QEMU guest time in the radio checks

All timing-sensitive QEMU checks pass `harness.QEMU_DETERMINISTIC`
(`-accel tcg,thread=single -icount shift=0,sleep=off`) so guest clocks follow
executed instructions rather than host load (verified across 1,392 loaded radio
runs with byte-identical console output). `checks/qemu-icount-audit.py` rejects
any guest launch without `-icount` unless explicitly exempted for multi-threaded
atomics (`checks/smp-ticket-lock.py`, `tools/check-smp.py`).

### The cause ping

[`checks/latency-cause-model.py`](../checks/latency-cause-model.py) runs 256
cache-line exchanges between CPU0 and CPU1 and 256 between CPU0 and CPU6 under
deterministic `-icount` (12 s guest budget, 250 ms exchange deadline, 37.2 s
host hang bound), then relinks a failing peer after four exchanges.
[`apps/latency/cause-ping.c`](../apps/latency/cause-ping.c) executes `YIELD` on
turn polls (completing in 4.0 ms vs 80.0 ms without `YIELD`) while idle vCPUs
execute `WFI`. [`checks/tick-footprint-budget.py`](../checks/tick-footprint-budget.py)
stops after 240 busy-tick windows.

### One tree, one build id

`sunstone_sort_inputs` and `sunstone_portable_text` in `cmake/aarch64-clang.cmake`
normalize input paths (`src/...`, `build/...`, `cache/...`) so identical trees
at different checkout paths yield the same `build-id.txt`
(`checks/build-id-checkout-path.py`). Separately, [`cmake/sunstone-source-revision.cmake`](../cmake/sunstone-source-revision.cmake)
embeds a 48-byte `a733_source_revision` (`SRV1`, 40-hex `HEAD`, known and dirty
flags) at link time without disturbing unchanged executables
(`checks/image-source-revision.py`). The runner records `git_revision` from
this object alongside `host_tree_git_revision`, `daemon_git_revision` and
`git_revision_host_tree_mismatch`.

### A run the host stops

[`checks/harness.py`](../checks/harness.py) (`run_qemu` and `until_booted`)
separates host load stalls from code failures. It retries a guest boot timeout
(`FAIL boot-timeout <wait>`, up to three attempts), a host kill bound (two
attempts) or a threaded model's wall-clock hang guard (exit 75,
`INCONCLUSIVE_EXIT`, two attempts). Repeated stalls exit 75 (`INCONCLUSIVE`,
never a pass). Kill bounds equal `kill_multiplier` (4) times the slowest loaded
run measured by `tools/measure-kill-limits.py` and stored in `tools/gate-slots.json`.
`checks/qemu-boot-inconclusive.py` ensures every multi-core QEMU launch uses
this harness (`checks/device-memory-capacity.py` boots ROM directly without a
boot wait). Threaded models express logical liveness in model progress (such as
two idle owner drain passes in `scheduler-owner`) rather than host wall time.

### Gate slots and the timing lock

[`tools/gate_slots.py`](../tools/gate_slots.py) bounds concurrent gates using
`~/.cache/sunstoneos/gate.lock.0..N-1` and `~/.cache/sunstoneos/gate-queue/`.
Slot count and `jobs_per_slot` are computed from measured host capacity in
[`tools/gate-slots.json`](../tools/gate-slots.json) (24 cores, 122 GB RAM,
reserving 3 cores, 32 GB RAM and CPU 23 for the board's xHCI IRQ).
The two-slot cap gives a landing and a worker ten jobs each on this host.
A third simultaneous gate would cut each to seven jobs. Worker gates
passing `--jobs` above their slot share are refused. Landing gates
(`--priority landing`) preempt waiting workers and may use reserved slot 0.

The kernel soak and the time-sensitive checks in [the check index](../checks/check-index.py)
take the exclusive timing lock after the parallel batch. These include the
NPU latency model, CPU performance counters, GPU conformance and the board
runner’s short process deadlines. Keep this list separate from the measured
timeouts read by [individual checks](../checks/run_limits.py). A change to scheduling should not
invalidate every model’s inputs. Tests of event order and instruction counts
run in parallel, even when they have a timeout to detect hangs.

## Match coverage to the change

| Change | Initial verification | Broaden when |
| --- | --- | --- |
| Documentation | Review statements and run `checks/docs-links.py` | Commands or build instructions changed |
| Build or packaging | Build affected target and inspect artifact | Toolchain, boot layout or shared config changed |
| Local driver behavior | Affected transfer, error and recovery cases | Shared clocks, DMA, interrupts or power changed |
| Scheduler, memory, DMA | Concurrency and ownership checks | Integration exposes shared-resource effects |
| External app adapter | Affected fixture and host parity | Model loading, scheduling or arithmetic changed |
| Numerical kernels | Kernel fixtures and deterministic reference comparison | Intentional arithmetic change requires accuracy study |
| Hardware repeatability | Predeclared repeated trial | Failure or variance changes the hypothesis |

## Resolve fixture setup before running cases

Build one valid baseline fixture with production preparation code and vary one
field per negative case. Compile changed harnesses before running runtime cases,
verify ELF symbols, privilege and GIC state before emulation, establish
prerequisite clocks/ownership through real setup calls rather than synthetic
state writes, and derive executable dependency inventories from linked objects
rather than whole compilation databases.

## Apply the shared check policy

Run standalone Python checks with `~/.cache/sunstoneos/venv/bin/python`
([`checks/host-requirements.txt`](../checks/host-requirements.txt)), except NPU
compiler/simulator checks which run in the pinned container
([npu-compiler.md](npu-compiler.md)). [`checks/harness.py`](../checks/harness.py)
enforces seven shared rules.

- **Assertions enabled.** Importing `harness` under `python3 -O` or
  `PYTHONOPTIMIZE` aborts immediately (non-importing checks keep the `__debug__`
  guard).
- **Non-recovering sanitizers.** `SANITIZE` includes `-fno-sanitize-recover=all`
  and `environment()` sets `UBSAN_OPTIONS=halt_on_error=1` and clears
  `DEBUGINFOD_URLS`.
- **Specific negative assertions.** `refused(action, reason, kind)` requires
  the declared exception containing `reason`.
- **Unified tool resolution.** `CACHE`, `CLANG` and `LLD` resolve from
  `SUNSTONE_CACHE`, `SUNSTONE_HOST_CLANG` and `SUNSTONE_HOST_LLD` (defaults
  `~/.cache/sunstoneos`, `/usr/bin/clang-21`, cached `ld.lld-21`).
- **Shared FreeRTOS shim ccache.** Host FreeRTOS fixtures cache shim objects in
  `build/host-shim-ccache` (~32 MiB limit, `SOURCE_DATE_EPOCH=0`) when optional
  [ccache 4](https://ccache.dev/) ([GPL-3.0-or-later](https://ccache.dev/license.html), checked 4.12.3) is on `PATH`.
- **Resumable step history.** `Steps` records commands in `steps.json` and
  archives retries into `<label>-attempt<N>.log` and `history`.
- **Single ELF reader and ranged emulation hooks.** `Image(path, layout_names)`
  reads segments, symbols and DWARF offsets. Use `hook_addresses` and
  `instruction_sites` instead of unranged Unicorn hooks where possible. SRAM
  launchers share [`checks/sram_launcher.py`](../checks/sram_launcher.py).

## Find the checks that cover a change

[`checks/check-index.py`](../checks/check-index.py) scans `checks/` dynamically
(never committing `checks/index.json`) to record docstrings, doc references,
required flags, cache areas, USB access and repository inputs (`CHECK_INPUTS`,
inferred paths and `#include` headers). A check is *pure-host* when it needs
only an output directory and no USB, cached evidence or built image.

```sh
python3 checks/check-index.py --json
python3 checks/check-index.py --verify
python3 checks/check-index.py --changed drivers/rtc include/a733_rtc.h
~/.cache/sunstoneos/venv/bin/python checks/check-index.py --check rtc-alarm-ownership.py \
  --run --output /absolute/new/directory
```

`--run` executes selected pure-host checks in RAM scratch when available, keeps
compact passing records (pass `--keep-full-output` to keep build outputs) and
retains failed outputs in full.

## Scan outgoing commits before a push

Install [`tools/git-hooks/pre-push`](../tools/git-hooks/pre-push) once per
repository with `git config core.hooksPath tools/git-hooks`. It scans added
lines in outgoing commits and blocks private key blocks, published API token
formats (GitHub, AWS, Slack, OpenAI, Anthropic, Google), credential filenames
(`.env*` except example/sample/template, `id_rsa`, `.pem`, `.p12`, `.pfx`,
`credentials.json`, `.netrc`), local session paths and assistant commit attribution.
Mark intentional test fixtures with `pre-push: allow`. When outgoing commits
touch the hook or its declared inputs, it also runs
`checks/pre-push-hook.py --output DIR`.

## Reuse valid evidence

Cite an earlier result only when source inputs, toolchain, configuration, test
fixtures and hardware state match. Comment-only edits need no rebuild when
recorded with source hashes. Keep the command, input hashes and the
[board result](evidence.md). Use a [snapshot](../tools/evidence-snapshot.py)
when the next build would overwrite a unique input. Repeating the output
path creates a new subdirectory and hard-links identical read-only files
from the first snapshot. Use `--reuse` to choose a different snapshot.
Leave shared files read-only.

```sh
python3 tools/evidence-snapshot.py --output "$snapshot" \
  --source path/to/runtime.c --artifact /absolute/path/to/image \
  --note 'Describe the check, result and remaining limitations.'
```

## Integration and repeatability

Milestones require acceptance evidence on the final candidate. Repeated trials
must declare their sample count or stopping rule in advance. Keep raw logs
outside Git and state untested requirements explicitly.

## Host validation rules

Host checks earn their cost when they test SunstoneOS logic, fault/recovery
paths or real code on both sides of an interface.

1. Cite a board record (`docs/hardware/a733-facts.json` or queue entry) or
   primary reference (Linux, TF-A, Arm/Allwinner manual) beside every modeled
   hardware or firmware behavior.
2. Link real code on both sides whenever SunstoneOS owns both sides.
3. Refuse any unmodeled register or operation (use `strict_mmio.h`,
   `host_link.py` and `tools/hw_facts.py` `GicModel`).
4. Add a pre-fix failing regression case for every bug fix and name it in the
   commit message.
5. Treat the board as ground truth. When hardware fails where a host check
   passed, fix the model and add a board-derived case in the same change.
6. Test board-readable modeled values against recorded board readings (such as
   `checks/hw-facts.py`). Always compare Non-secure GIC priorities through
   `include/a733_gic_priority.h` or `GicModel` (stored `0xd8` reads `0xb0` at
   Non-secure EL1, which single-security-state QEMU cannot show).

### Strict register model and host link

`checks/host/strict_mmio.h` requires a source citation and write hook per
register, refusing undefined offsets, wrong widths and undefined values.
`checks/host_link.py` compiles unchanged driver C files with
`checks/host/mmio/a733_mmio.h` ahead of `include/a733_mmio.h` (as used by
`checks/watchdog-ownership.py` on `drivers/watchdog/a733_watchdog.c`).

### Checks pending re-qualification

Listed under `REQUALIFICATION` in `checks/check-index.py` (runnable manually,
excluded from full gate until uncited modeled behaviors are replaced).

| Check | Uncited behaviors |
| --- | --- |
| `a733-pcie-trace`, `pcie-qemu` | ATU/PHY/link/speed latencies, NVMe ready model, PCI D3 and post-PERST link loss (no PCIe board run exists). |
| `io-native-ordering` | TWI status timing (30 µs flag delay), initial WDT0 values and posted-store DSB completion. |
| `memtest-machine` | `SCTLR_EL1` reset, page walk, `PAR_EL1`, `DC ZVA`, counter step and cache geometry. |
| `power-write-order` | PMIC bus latency and START status (`0x18` vs `0x08`), USB reset minima and initial values. |
| `provider-clock-reference` | Bit-level healthy values of USB2, radio, CE and TWI clock/pin fixtures. |

### Uncited layers in checks that stay in the gate

These link real SunstoneOS code over an uncited device or service stub. Any
edit adds citations or links the real counterpart.

| Check | Uncited layer |
| --- | --- |
| `rtc-alarm-ownership` | RTC alarm and callback register model |
| `sd-return-close`, `storage-read-retain`, `a733-mmc-adaptive-voltage` | MMC card model and PMIC register words |
| `usb-generic-host` | USB peripheral traffic (outside pinned RPLIDAR facts) |
| `usb-host-ready-work` | xHCI controller timing and events |
| `os-gpu-thermal` | GPU service replies and thermal input |
| `os-thermal-cadence` | Delayed sensor reads, clock completion and GIC |
| `qemu-os-boot` | Virtual board thermal, PMIC, clocks, USB, NPU and GPU services |
| `reset-latency` | WDT0 model |
| `board-probe-abort` | GPIO and crumb register behavior |
| `dma-adopted-return` | DMA and CCU offsets and busy behavior |
| `jpeg-advance` | Completion delay values |
| `npu-queue`, `npu-board-capture`, `npu-idle` | NPU device model, USB device stub, idle gating registers |
