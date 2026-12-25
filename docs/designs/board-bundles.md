# Board-test bundles for the memory, GPU and NPU paths

**Status: retired.** The host bundling tool `tools/prepare-board-bundles.py`
and its host check were deleted. The Read-bundle register reader
`tools/board-bundles-next-read.py` (tested by `checks/board-bundles.py`) and
the bundle applications under `apps/` remain in the repository. This document
preserves the design of that retired tool and its recorded host measurements.
Memory, Neural Processing Unit (NPU) service, Graphics Processing Unit (GPU)
service, and arbiter rows were open when the tool was retired. Every bundle
path stays implemented and host-modeled until a board run records physical
evidence.

When active, the tool refused four classes of rows.

- The memory row was refused because the capped renewal handler
  `monitor_renewal_cap` did not exist (`platform/a733/monitor.S` renewed
  without an upper bound) and `apps/memtest/check.py` lacked
  `validate_bundle()`.
- The NPU service, GPU service, and dispatcher rows lacked preparation modules
  that admitted those builds, and the arbiter row (`apps/accelerators/prepare.py`)
  named no admission values.
- Every row whose `admission` field was `None` was refused because no owning
  package had declared the identifying build fields.
- Every Terminal row whose runner did not declare `COMPLETION_COUNTS` was
  refused because no runner declared that constant.

The tool converted the host build output of each memory, GPU, and NPU test path
into a read-only bundle and a board-test queue submission without contacting
the board or submitting jobs. The board test plan ordered those tests by their
risk of losing the USB connection.
[The single-core bundle design](board-bundles-next.md) extended the same tool
with rows that one CPU core can run.

## Rows and recovery classes

The tool maintained a fixed table of rows, assigning each row to one of three
recovery classes.

- **Monitor.** The runner used the returning-ROM transport. The image's
  Exception Level 3 (EL3) monitor forced a return to the boot ROM's USB
  recovery mode (FEL) through its secure timer. That return works as long as no
  bus access stalls, no CPU or Direct Memory Access (DMA) write corrupts the
  monitor's code, vectors, stack, or state, and the system counter advances.
  The tool ran `nm` on the bundle's `image.elf` (whose loadable segments
  `validate_bundle()` bound to the uploaded bytes). It refused any Executable
  and Linkable Format (ELF) binary that lacked a symbol table or
  `monitor_entry`, or that defined symbols starting with `dcd_`, `hcd_`,
  `tud_`, `tuh_`, `usb0_` (USB stacks and the shared USB0 loop),
  `a733_cpu_start_`, or `a733_cpu_secondary_` (secondary-core power-up).
  Because memory runs renew the timer deadline, a memory image also had to
  define `monitor_renewal_cap`, the marker of the capped renewal handler
  described below.
- **Terminal.** Every other runner fell into this class. The retired supervised
  runners (deleted on 2026-12-14) kept the A733 port lock after every outcome
  until whole-board power removal was confirmed. Because a Terminal test ended
  the board's session until power removal, none ran while physical reconnect
  was unavailable.
- **Excluded.** Tests requiring an accessory, a voltage or clock change, or an
  intentional hang (GPU and NPU hang reset, voltage and clock changes, display
  output, and power domain 5) had no bundle prepared by the tool.

| Rows | Class | Plan position |
| --- | --- | --- |
| Memory qualification: three map steps | Monitor | After an independent watchdog record exists, then after rank 7 and before rank 8 |
| NPU service in the OS image, GPU service in the OS image, GPU and NPU jobs under the memory and power arbiter, recognition dispatcher | Terminal | One per power cycle, in this order, after power removal |
| GPU and NPU hang reset, voltage and clock changes, display output | Excluded | After physical recovery |

**Monitor gate.** The queue accepted a peripheral test only with the
prerequisite `independent-watchdog-rom-return` or `supervised-ram-recovery`. No
record qualified for the first ([docs/a733-smp.md](../a733-smp.md)). The
monitor's secure timer could not substitute for an independent watchdog because
a watchdog recovers from an interconnect stall, whereas a stall on the first
access to untested DDR hangs the monitor as well. Running the memory rows
earlier required the queue owner to define a monitor-timer prerequisite and the
user to accept that uncovered stall risk in writing, after which the tool
changed one constant.

**Position.** Known results ran before new code, so rank 7 re-ran a frozen ELF
that had already passed. A memory run could lose USB through a bus stall or
through a non-linear address decode that aliased a tested DDR write onto the
monitor. Memory qualification's alias probe could not detect every non-linear
decode, and its page signature only bounded the damage. Rank 8 could hang a
secondary core outside any forced return, so placing memory before rank 8
judged a decode fault less likely than a secondary-core hang under load. Memory
submissions required ranks 1 to 7 in the same power cycle, with rank 3
reporting `dram_mib` equal to 12,288 and rank 6 reporting the boot clock. NPU
ran before GPU among Terminal rows because GPU firmware writes memory
autonomously ([docs/remote-writers.md](../remote-writers.md)), creating more
potential failure causes to separate.

## Memory runs

The [memory qualification design](memory-qualification.md) owns the test
patterns, loops, sub-slice size, cache maintenance, barriers, instruction
budgets, result record, step table, and 20 s run clamp. Each run renewed the
monitor's 2 s deadline with Secure Monitor Call (`SMC`) `0x734` every 200 ms.
Memory qualification's `prepare()` derived each run's step and
`validate_bundle()` enforced it.

**Capped renewal (open).** `monitor_sync` existed only in builds with
`SUNSTONE_USB_RUNTIME` and renewed without limit. Every `SMC 0x734` set
`CNTPS_CVAL_EL1` to the current count plus 48,000,000 ticks (2 s at 24 MHz) in
[platform/a733/monitor.S](../../platform/a733/monitor.S), so a hung loop that
kept issuing `SMC 0x734` would never return. The memory target required a
renewal handler that sets the deadline to the earlier of `current + 2 s` and
`entry + 22 s`, guaranteeing return within 22 s inside the host's 30 s return
window. That handler had to build without `SUNSTONE_USB_RUNTIME`, store the
entry count in EL3 memory inaccessible to Exception Level 1 (EL1), and export
`monitor_renewal_cap`. Without it the tool prepared no memory bundle.

**Map steps.** Each run contract specified a physical address map limit.
Level-1 translation-table entries at or above that limit stayed invalid while
`SCTLR_EL1.M` was 1, preventing speculative or prefetch accesses above the
limit once the Memory Management Unit (MMU) turned on. Both the alias probe and
the address-line test paired addresses only below the limit, with the alias
probe running first. In the memory target, `platform_init` read the map limit
from the contract before writing the level-1 table and enabled only entries
below it before turning on the MMU. `TCR_EL1.IPS` was 2 (40-bit physical
address space) in `platform.c`.

| Step | Tested range | Map limit | Offset bits probed and paired | New risk in its first run |
| --- | --- | --- | --- | --- |
| 1 | `0x4400_0000`-`0x8000_0000`, 960 MiB | `0x8000_0000` | 6-29 | DDR outside the two checked pages |
| 2 | `0x8000_0000`-`0x1_0000_0000`, 2,048 MiB | `0x1_0000_0000` | 6-31 | Physical bit 31 |
| 3 | `0x1_0000_0000`-`0x3_4000_0000`, 9,216 MiB | `0x3_4000_0000` | 6-33 | First access above 4 GiB |

The three steps cover 12,224 of 12,288 MiB. The protected 64 MiB window at
`0x4000_0000` holds `boot0` and launcher memory, the image, the monitor, and
the result record. The first run of step 3 probes address bits 32 and 33 before
any other write above 4 GiB.

**Runs.** The first run of each step writes a page signature over every tested
page below its limit and then runs march tests. Step 1's first run also runs
the bandwidth and latency harness. Later runs of step 3 resume marching from
the previously recorded address. The final run of step 3 repeats the page
signature over the tested map with a new seed as a stability check. If a DMA
admission record exists, it also runs the DMA0 cases (the bit 32 and bit 33
guard matrix and two cache-maintenance cases, at most 8 transfers of at most
1 MiB each). `prepare(previous_record)` placed those DMA0 cases in the final
march run when the remaining march left at least 1.6 s (1.5 s for the signature
plus eight 10 ms DMA0 deadlines), or prepared a separate final run otherwise.
Every run uploaded the complete image and its 64-byte contract so no run
depended on image bytes left in DDR by an earlier run.

**Chaining.** The coordinator saved each run's record, and the host tool
prepared the next run from it. A record chained only when it showed an
image-initiated exit, every required field present, an alias-probe pass, an
address-line pass, a page-signature match, no external abort, and no expired
DMA0 deadline. `prepare()` embedded the previous record's hash in the contract,
and `validate_bundle()` verified it. Any other record retained the board,
blocking all further uploads (including rank 8 and Terminal rows) until the
user reviewed the record, and after a DMA0 expiry until a FEL read also showed
DMA0 idle. The memory row's `stop_condition` documented that rule. The
coordinator could stop at any run boundary, with coverage equal to the union of
recorded ranges. Step 3's address-line and page-signature passes checked
decoding across the full map, catching any high address bit that aliased one
range onto another even if every march passed.

Memory runs executed on one Cortex-A55 core at the 494 MHz boot clock, where
CPU speed limited the march to 1.0 to 1.6 GB/s. The estimated chain was 4 to 6
runs ([record](../evidence/board-bundles.jsonl),
`board-bundles-memory-chain-estimates`).

The memory qualification package owned the step table and the 20 s clamp,
taking the map limit, time budget, and seed from the contract. Its mapping
check and host golden-word comparison used the step's limit. Unicorn emulation
fixtures verified that a step 1 contract accessed nothing at or above
`0x8000_0000`, installed no valid descriptor at or above the limit when the MMU
enabled, and made `prepare()` refuse every retaining record.

## Data flow and ownership

1. **Inputs.** Each owning package built its image under
   `~/.cache/sunstoneos/build/<package>/`, and the bundling tool built nothing.
   The coordinator supplied one JSON file mapping each row name to the keyword
   arguments of that row's `prepare()` (excluding `output`). The tool converted
   every string to a path and added `output`, skipping and recording any row
   without inputs.
2. **Run directory.** The outer process exclusively created
   `~/.cache/sunstoneos/evidence/board-bundles-<date>-<n>/` and executed the
   preparation step once inside the sandbox below without loading any
   preparation module in the outer process.
3. **Preparation and admission.** For each row, the sandboxed step called the
   module's `prepare()` into `<row>/bundle/`. Every `prepare()` returned
   `validate_bundle(output)` (the path's admission rule and hash check). Each
   row named identifying fields in `admission` (such as an arbiter schema) and
   refused mismatches or `None` so an image from one path could not carry
   another row's expected result. The bundle layout matched what the runner's
   `--bundle` expected (OS-image bundles stored files under `board/` and
   `assets/`). A refusal affected only its row, `run.json` recorded every
   outcome, and the tool exited with status 1 if any row was refused.
4. **Freezing.** The step removed write permission from every entry under
   `bundle/`, leaving that directory as the single copy of each file.
5. **Artifacts.** The step walked `bundle/` recursively, hashed each regular
   file once, and wrote the submission artifact list to `<row>/artifacts.json`.
6. **Snapshot.** `tools/evidence-snapshot.py` wrote `<row>/snapshot/` with the
   path's sources and `artifacts.json` as its single `--artifact`, refusing the
   row if any listed source was dirty in `worktree_status_before_copy` and
   recording the manifest's source revision.
7. **Submission.** Submissions used kind `peripheral`. Terminal prerequisites
   copied the runner's `PREREQUISITES` set, while Monitor rows required
   `independent-watchdog-rom-return`. Queue timeouts were 1,200 s for Monitor
   rows and the computed attempt bound for Terminal rows. The tool validated
   each submission with `submission()` from `tools/board-test-queue.py`.

At claim time, each Terminal runner's `claimed()` re-hashed the bundle and
checked prerequisite bindings, while the Monitor transport re-ran
`validate_bundle()` in `ready()` before launch. Terminal procedures required
ranks 1 to 5 and rank 9 earlier in the same power cycle. A Terminal test passed
when its jobs completed and every output matched its host reference (for the
NPU row, one admitted model).

**Completion counts.** Section 1.3 of
[docs/performance-architecture.md](../performance-architecture.md) allowed
one-tick fallback waits in `pvr_gpu_service.c` and `npu_service.c` only until
board evidence established interrupt delivery. That evidence consisted of three
counts per job (completions observed by interrupt, completions observed by the
fallback, and client wake-ups). At retirement, `pvr_gpu_service.c` counted no
completions, and `npu_service.c` incremented `irq_completions` inside
`irq_progress()` for both interrupt and fallback paths. The tool therefore
refused any Terminal row whose runner failed to declare the module-level
literal `COMPLETION_COUNTS = ('interrupt_completions', 'fallback_completions',
'client_wakeups')`, parsed via Python's `ast` module. Expected results recorded
those counts as measurements rather than pass conditions. Separating the three
counts per job, carrying them in job results, declaring `COMPLETION_COUNTS` in
`tools/check-a733-os-supervised.py` and
`tools/check-a733-accelerators-supervised.py`, and naming admission values for
the NPU, GPU, dispatcher, and arbiter builds remained open work for that tool.

## Guard against board contact

Because preparation modules imported code that also drove USB
(`apps/npu-finite/host.py` and `apps/gpu-finite/prepare.py` imported
`tools/check-a733-smp*.py` and `tools/usb-access.py`), the preparation step ran
inside a Linux `bubblewrap` sandbox:

```sh
/usr/bin/bwrap --ro-bind / / --dev /dev --proc /proc --tmpfs /sys --tmpfs /tmp \
  --tmpfs /run --bind <run directory> <run directory> --unshare-all \
  --die-with-parent --clearenv
```

Only `PATH`, `HOME`, `LANG`, and `PYTHONDONTWRITEBYTECODE=1` were passed into
the environment. Inside the sandbox, `/dev` contained only the 14 standard
pseudo-devices (`core`, `fd`, `full`, `null`, `ptmx`, `pts`, `random`, `shm`,
`stderr`, `stdin`, `stdout`, `tty`, `urandom`, and `zero`), `/sys`, `/tmp`, and
`/run` were empty (hiding USB and session sockets), queue databases were
read-only, and network access was unshared. Child processes, including `git`
run by `evidence-snapshot.py`, inherited that view. The sandbox entered the run
directory with `--chdir`, cleared `PWD` before loading modules, required inputs
outside `/tmp`, `/run`, and `/sys`, and aborted if `bwrap` failed to start.

## Interrupts, memory and synchronization

The host tool performed no polling, blocking in a single wait on the sandbox
process. Bundles were small (the eight-core launch bundle was 548 KiB) and
hashing streamed in 1 MiB blocks. On the board, interrupts, core placement, and
cache policy belonged to each test path. Terminal rows returned evidence over
the shared USB0 loop, which polled once per tick while USB0 interrupt delivery
remained unqualified (permitted by section 1.3 of the performance
architecture). On the host, exclusive directory creation isolated concurrent
runs, and the snapshot refused any source or revision change during copying.

## Queue timeouts

The tool calculated each row's queue timeout from its runner, transport, and
bundle file sizes.

- **Monitor (1,200 s).** Covered one worst-case attempt consisting of 615 s for
  the churn guard's waits before two re-enumerations (the guard waited at most
  6 s after an error), 435 s for transaction and return bounds (120 s each for
  upload, contract write, and record read, 15 s each for three short commands,
  and the 30 s return window), and 150 s of margin. Stopping during the guard
  wait occurred before launch and left the board in FEL.
- **Terminal (computed attempt bound, at most 3,600 s).** Followed the order of
  `run_session` for one supervised attempt, bounding each FEL request with
  `transfer_timeout()` from `tools/check-a733-smp.py` (15 s plus 1 s per
  250,000 bytes rounded up, read statically without importing the script). The
  sum covered 615 s for one re-enumeration guard wait, 45 s for version,
  pre-launch watchdog read, and `exe`, 80 s for five SRAM backup reads, per-file
  overhead (15 s watchdog read plus write and readback), the 19 s or 59 s
  capture window, 111 s for refusal report, watchdog read, and five SRAM
  restores after a missing native device, and 60 s of margin. Any row exceeding
  3,600 s was refused.
- **Read bundle (120 s).** Covered register reads with no re-enumeration.

## Qualified figures

| Metric | Budget | Result | Record |
| --- | --- | --- | --- |
| Entries visible to preparation and its children | 14 `/dev` entries; empty `/sys`, `/tmp`, `/run`; 4 environment variables | met | `board-bundles-host-sandbox-measurements` |
| Sandbox start time | 100 ms | median 2.9 to 3.3 ms | same |
| Bytes read from `bundle/` outside `prepare()` | the bundle size, one pass | equal to the bundle size | same |
| Writable entries in `bundle/` during the artifact pass | 0 | 0 | same |
| Monitor images accepted that should be refused | 0 | 0 of 10 injected cases | same |
| Rows refused for the wrong build, no admission values, no `COMPLETION_COUNTS`, or a bound over 3,600 s | all | all 6 injected cases | same |
| Memory runs per chain, chain wall time, fixed cost per run, re-enumerations | estimates | not measured | `board-bundles-memory-chain-estimates` |

The retired host check tested the tool on fixture rows including a nested
OS-image layout, a stripped memory ELF, and an ELF linked with
`--discard-locals`. Because the check's name matched the device-access pattern
in `checks/check-index.py`, the index treated it as device-capable and ran it
only when requested explicitly. No fixture referenced a USB path or lock file,
so a broken sandbox failed the check cleanly.

## Left out

- **Board contact.** The tool never submitted, claimed, ran a runner, or read
  board state. The coordinator held the queue token and per-port lock.
- **Short runs without renewal.** Unrenewed runs would require many more
  re-enumerations without automated reconnect and would weaken memory
  qualification's cache-line bound. Without capped renewal, memory rows stayed
  unprepared.
- **CPU startup and multicore bundles.** Those belonged to the primary agent,
  which could add rows in the same format and introduce a new recovery class if
  needed.
- **A generated plan table.** Ranks 1 to 9 consisted of ROM queries,
  `tools/run-*.py` runs, and frozen ELFs without preparation modules, so
  generating that table would have required a second schema.
- **Recovery tracking and retries.** Those belonged to the queue and the
  coordinator. A failed bundle was prepared again only when an input changed.
