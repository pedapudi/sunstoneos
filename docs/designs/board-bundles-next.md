# Board-test bundles for the single-core paths

Status by component.

- **Retired.** `tools/prepare-board-bundles.py` (which generated Read and
  Returning bundles, controlled outcomes, runbooks, and rows 1 to 34) was
  deleted. The register reader `tools/board-bundles-next-read.py` and the
  bundle applications under `apps/` remain in the repository. This page
  documents those remaining components alongside the historical design of the
  retired bundler.
- **Host-tested.** `checks/board-bundles.py` (the register reader),
  `checks/board-bundles-apps.py`, and the QEMU and host models of the returning
  images.
- **Qualified on the board.** Rows 1 to 4, 6 to 8, and 20 to 24 on port 3-3,
  and row 28 on port 3-1 (records below).
- **Open.** Row 10 (refused until its runner declares completion counts and its
  owner names admission values) and the items listed under Open work.

This design extends [the bundle tool design](board-bundles.md) and follows
[performance-architecture.md](../performance-architecture.md). The bundler
prepared frozen, read-only bundles, runbooks, and queue submissions for
single-core hardware tests without contacting the board. Rows followed ranks 1
to 9 of the board test plan. Rank 7 (eight-core execution) did not return on
port 3-1 in two lifetimes during that phase, leaving rank 8 blocked for the
bundle plan. Predictions and board results for the executed rows are recorded
in [the evidence records](../evidence/board-bundles-next.jsonl).

## Recovery classes

Read and Returning cover single-core tests, while row 10 uses the Terminal
class from [board-bundles.md](board-bundles.md).

- **Read.** One fixed host script, `tools/board-bundles-next-read.py`, was
  copied unchanged into every Read bundle as `board-read.py` and hashed there.
  Each bundle supplies only a JSON word list (`WORDS.json`). The reader saves
  the 128 bytes of FEL scratch memory at `0x71000` with `read`, then executes
  `readl` commands. Each `readl` writes a 48-byte AArch32 stub plus one 4-byte
  word slot (always the first 52 bytes of scratch) and runs it in the boot
  ROM's context (`fel.c` and `aw_fel_readl_n` in the A733 `sunxi-tools` build,
  revision `b92f4ed` with pull request 259 applied). Saving 128 bytes therefore
  covers every `readl`. The first FEL write of a session also clears `SCTLR.I`
  in the ROM's context because `aw_fel_write` calls `aw_disable_icache` when
  `icache_fix` is enabled for the A733 ([boot.md](../boot.md)). The reader
  fetches each condition word in its own `readl`, compares it under its mask
  and value, and skips dependent words on mismatch. Afterward it restores the
  128 scratch bytes with `write`, reads them back, and compares them. A stalled
  or aborted read hangs the ROM and requires power removal.
- **Returning.** A single-core FreeRTOS image built on the returning platform
  and launched by `tools/check-a733-kernel.py`. The Exception Level 3 (EL3)
  monitor's secure timer forces a return to the boot ROM 2 s after entry,
  recovering from a CPU hang while remaining exposed to a stalled bus access.
  Each run re-enumerates the board twice. The Monitor class `nm` symbol check
  applies and also refuses any image defining `monitor_sync` (the uncapped
  renewal handler).

**Gates.** Six hardware blocks have no software clock gate or reset. Those are
the Clock Control Unit (CCU), the CPUS-domain Reset and Clock Control Unit
(R_CCU), the Security ID (SID) eFuse block at `0x03006000`, the CPU
Phase-Locked Loop (PLL) block at `0x08870000`, and the `SPC` (`0x02054000`) and
`S_TZMA` (`0x07003000`) security controllers. The pinned device tree names no
clock or reset for SID or CPU PLL, and vendor BL31 writes both security
controllers on every cold boot without prior clock or reset setup
(`sunxi_security.c`). A prior record from the same port and power lifetime
admits words in those blocks. Without one, a read there is a first access and
runs after bundles that do not require it. Every other register word requires a
condition word. The oscillator register `0x07090160` (the Real-Time Clock
(RTC) crystal oscillator register `DCXO`) sits behind the bus gate and reset of
`R_CCU + 0x20c` bits 0 and 16, so reads of it are gated on that word.

**Order.** Known results run first, and each first access to a new register
block runs after every bundle that can execute without it, limiting the cost of
a bus stall to later bundles. Every Returning run repeats the cache-off helper
and SRAM survey. No bundle touches DRAM outside the 128 MiB mapped by every
Returning image. Memory rows still wait for an independent watchdog record or
written user acceptance of an uncovered bus stall.

## Rows

| # | Class | Bundle |
| --- | --- | --- |
| 1 | Returning | Fault capture on core 0: a load from `0x4_0000_0000`, above every valid level-1 entry |
| 2 | Returning | Kernel check built with the counter option; base of bundle 4 |
| 3 | Read | CCU `+0x580`, `+0x588`; R_CCU `0x20c` as condition, then the oscillator word; CPU-L PLL and mux words |
| 4 | Returning | Event counters, core-0 walk A/B and idle WFI in three stages |
| 5 | Read | R_CCU `0x1ac` bit 0 as condition, then the policy and status words of domains 1, 4 and 5 |
| 6 | Returning | PMIC service task and power-domain owner, read-only: S_TWI0 timing, 32 DCDC2 and DCDC4 snapshots |
| 7 | Returning | Domain 1 ON through the owner, with status read back to back up to the 10 ms bound |
| 8 | Returning | DRAM bus priority: gates, Non-secure NSI field reads of ports 2, 14 and 15, table write and readback |
| 9 | Read | Speed-bin word, PLL_NPU, NPU CCU words, domain-4 policy and status, SYSCTRL `0x03000008` |
| 10 | Terminal | NPU single-core image through `tools/check-a733-npu-supervised.py`; refused |
| 11 | Returning | GPU provider readiness, port 3-1 |
| 12 | Returning | GPU TOP5 and CORE6 ON and OFF twice, no GPU register access |
| 13 | Returning | GPU power and identity in two ON/OFF cycles |
| 14 | Read | SID speed bin, CPU-L, CPU-B and DSU PLL and mux words (clock part of record B1 of [cpu-a76-dvfs.md](cpu-a76-dvfs.md)) |
| 15 | Returning | DCDC3 and DCDC5 snapshots (`apps/board-bundles-power/cpu-supply.c`), read-only |
| 16 | Returning | GPU wrapper reads after the default ON |
| 17 | Returning | GPU core identity as the vendor probe reads it, then after the vendor secure configuration |
| 18 | Read | CCMU and PRCM security switches, S_TZMA, SPC port 14 status |
| 19 | Returning | GPU firmware start after the vendor timer record and secure configuration |
| 20-24 | Returning | CPU operating-point steps 1 and 3 to 5 of [cpu-top-opp.md](cpu-top-opp.md) (below) |
| 25 | Returning | GPU firmware start, one health check, firmware stop and OFF |
| 26 | Returning | Bundle 25 again in the same lifetime with no power removal |
| 27 | Read | Clock-audit dump of CCU, PRCM, CPU PLL and RTC clock words for [the clock audit](../clock-audit.md) |
| 28 | Returning | First GPU job: the fixed 32-lane compute job between health check and stop |
| 29 | Returning | Eight timed GPU compute jobs on one context |
| 30-33 | Returning | CPU step 6: top points held across the ROM return, then rail and boot-word reads, then rails restored to 800 mV |
| 34 | Returning | Two GPU integer matrix products with exact sums, cleanup and OFF |

Rows 1 to 9 and 20 to 24 run on port 3-3. Rows 11 to 13, 16, 17, 19, 25, 26,
28, and 29 run on port 3-1 after row 11 in the same power lifetime. A GPU
firmware row is the final GPU image of its lifetime when its runbook states so.
Row 10 runs at 492 MHz, and runs at 852 MHz only when row 9's speed bin
qualifies and row 6 verified DCDC2 at 800 mV. The voltage-change approval rule
in [docs/hardware.md](../hardware.md) covers CPU-L, CPU-B, DCDC5, and DCDC3,
which the 852 MHz NPU point leaves unchanged.

## Controlled outcomes

The kernel runner quarantines an instance on any unexpected nonzero status.
Each Returning row defines controlled outcomes matched against the complete
result record and serial log. When an outcome matches, the run ends without
quarantine, the runner stores the parsed Exception Level 1 (EL1) values in
`session.json`, and the admission layer accepts the session as a warm-return
link carrying those values. Any other nonzero status still quarantines the
instance. A controlled outcome is a recognized diagnostic stop, and the
operator still applies every gate decision explicitly.

- **Bundle 1.** Status 1, one `FAIL exception` line, `ESR_EL1` exception class
  `0x25` with a level-1 translation fault in the Instruction Specific Syndrome
  (ISS), `FAR_EL1` equal to `0x4_0000_0000`, and `ELR_EL1` inside the test
  function.
- **Bundle 4.** Status 2, interrupt 29, log markers for completed counter and
  walk stages plus the Wait For Interrupt (`WFI`) stage start, and a progress
  record at `0x42000080` holding magic `0x3130535342344242`, stage 3, wake
  count below 1,000, and last wake timestamp more than 48,000 counter ticks
  (two ticks) older than the monitor's `end_counter`. This indicates the core
  stopped waking from `WFI` on Private Peripheral Interrupt (PPI) 30. The
  runner reads those four words through the outcome's `progress` key.
- **Bundle 6.** Status 1 after the summary with `BOUND permille=...` and
  `FAILED board bundle 6: provisional step bound`, indicating that bus steps
  exceeded the provisional timing bound or a measured byte exceeded 110% of
  nine bit times. Dependent steps then skip execution. A supply, snapshot, or
  record mismatch prints `FAIL` and is uncontrolled.
- **Bundle 7.** Status 1 with the power-domain owner's `FAILED` record and
  status trace bracketed by `FAILED board bundle 7: domain 1` and `TRACE END
  board bundle 7`, blocking further Power Policy Unit (PPU) writes in that
  lifetime. If the owner refuses before any PPU write (closed CCU or PPU gate,
  unverified DCDC2, or disagreeing policy and status), the image exits with
  status 0 and an inconclusive record, and bundle 8 then observes domain 1 off.
- **Bundle 8.** Status 1 with one `FAIL exception` line whose ISS is a
  synchronous external abort, `FAR_EL1` matching one of the twelve read words
  of ports 2, 13, 14, and 15, and `ELR_EL1` inside the access function (one
  outcome per word), or status 1 with a readback mismatch naming its stopping
  field. An `SError` from a posted write matches no controlled outcome. After
  an abort, a Read bundle provides the Secure view of the same fields. If
  domain 1 is not ON or a gate is closed, the image skips all NSI accesses and
  exits with status 0 (inconclusive). Because a Secure-only NSI can return
  zeros to Non-secure reads, all-zero inherited fields are marked as possibly
  protected, and the subsequent write readback separates the two cases.
- Rows 25 to 29 and 30 to 34 define their own controlled failures in the row
  table.

## Bundle designs

**Bundle 4** (`apps/board-bundles-cpu/main.c`) runs three stages in one
priority-1 task. Because `a733_cpu_pmu_begin` masks IRQs only around its own
register accesses, the image masks IRQs across each counter and walk region.
Each stage logs a marker and updates the progress record. The `WFI` stage
starts only if elapsed time from monitor entry is under 0.9 s so it completes
before the 2 s monitor deadline, exiting with status 0 (inconclusive)
otherwise.

- **Counters.** Measures 64 empty regions (minimum, median, maximum of cycles
  and `INST_RETIRED`), 2,000 Arithmetic Logic Unit (ALU) instructions to check
  `INST_RETIRED` accuracy, a loop of at least 1 ms comparing cycles against
  `CNTPCT` to measure the actual CPU-L rate against bundle 3's configured rate,
  Performance Monitoring Unit (PMU) identification registers (`PMCR_EL0`,
  `PMCEID0_EL0`, `PMCEID1_EL0`), and one load per cache line across a cleaned
  and invalidated 64 KiB buffer to verify `L2D_CACHE_REFILL`.
- **Walk A/B.** Executes blocks of 1,024 iterations of `TLBI VMALLE1`,
  `DSB ISH`, `ISB`, and one load. Iteration `k` loads line `k` of 2 MiB block
  `k` (`base + (k << 21) + (k << 6)`), spreading accesses across distinct
  blocks and cache sets so cached descriptor walks hit L1/L2/L3. No load
  targets the non-cacheable result block or the block holding the image,
  stacks, and PMU state. After one discarded warm-up block, twelve blocks run
  in ABBA order switching `TCR_EL1` between `0x200803019` (A, uncached table
  walks) and `0x200803519` (B, cached table walks as configured by
  `platform_init()`). Each block records `CNTPCT` and six PMU events, requiring
  `DTLB_WALK == 1024`, `ITLB_WALK == 1024`, and a calibration region counting 0
  data walks and 1 instruction walk (`apps/board-bundles-cpu/walk.h`). The
  switch sequence is `MSR TCR_EL1`, `ISB`, `TLBI VMALLE1`, `DSB ISH`, `ISB`.
  Because no translation-table write follows the final flush in
  `platform_init()`, uncached and cached walks see identical descriptors
  (verified by `checks/board-bundles-apps.py`). The image reads `CCU + 0x588`
  and refuses the stage if `MBUS_DFS_EN` is set. Recording CPU-B and DSU rates
  for [cpu-table-walks.md](cpu-table-walks.md) requires a companion Read
  bundle.
- **WFI.** Over 1,000 scheduler ticks, the task calls `a733_cpu_idle()`
  (`DSB SY`, `WFI`) with IRQs unmasked so the tick interrupt wakes it directly
  without running the idle task. After each wake it reads `PMCCNTR_EL0`, event
  counters, and `CNTPCT`, updating the progress record. The Cortex-A55
  Technical Reference Manual (`100442_0200_00`, section A4.4.1) documents clock
  gating at the top of the core tree during `WFI` without specifying
  `PMCCNTR_EL0` behavior, so this stage measures it directly.

**Bundles 6 and 7** (`apps/board-bundles-power/`) initialize the Power
Management Integrated Circuit (PMIC) provider, rail ledger, and power-domain
owner using `S_TWI0` pins PL0 and PL1 (function 2, pull 1, drive 1), ending
1.5 s after monitor entry. A priority-2 service task calls
`a733_power_service_step()` while a priority-1 client issues requests. A
recording shim observes every `S_TWI0` access (classifying flag polls after
START or byte transfers and STOP polls) and timestamps every owner access with
`CNTPCT`. Output prints the summary and verdict first, then detail lines until
256 bytes of log space remain, followed by an omitted-line count.

- **Bundle 6** records the owner adapter's mapping result and `PAR_EL1`
  translation of domain 1 (requiring `Device-nGnRnE` and outer-shareable
  attributes). Per-phase detail lines report `CNTPCT` span, scheduler ticks,
  bus conditions, bytes, STOPs, initial flag state, and maximum poll count.
  Wire time is computed from 2 bit times per START, repeated START, or STOP and
  9 bit times per byte. The summary buckets step ratios against wire time at
  1,000, 1,050, 1,100, and 1,268 permille (rounded up from ticks). At park, the
  service task times 256 iterations each of `DSB SY`-fenced control reads,
  discarded plain reads, dependent plain reads, adapter time/read calls, task
  checks, and trace calls, recording `MPIDR_EL1` `Aff1`. Passing requires steps
  within `BB_BOUND_PERMILLE` (1,268 permille of measured wire time plus 40 µs
  on the first step), byte times within 110% of nine bit times
  ([pmic-access.md](pmic-access.md)), both supplies verified, all 34 snapshots
  equal to `0xff9e`, and at least one recorded step. Re-spins (polls beyond the
  second per phase) are reported without gating pass or fail.
- **Bundle 7** reads domain 1 registers, issues the owner's ON command to the
  PPU, and polls status back to back until ON or 10 ms elapse, recording every
  state transition with adjacent `CNTPCT` timestamps. The owner's own 10 ms
  bound follows that spin, so failure can take up to 20 ms. Because domain 1
  stays ON until power removal, the bundle provides one sample per board
  lifetime.
- **Bundle 6 does not read the Generic Interrupt Controller (GIC) pending bit
  of `S_TWI0`'s interrupt** (SPI 203, INTID 235). Because the monitor leaves
  `GICD_CTLR.DS` at 0 and keeps shared interrupts out of Group 1 Non-secure, a
  Non-secure read of a Group 0 pending bit always returns 0. The controller's
  own flag shows interrupt assertion per byte, while GIC delivery is qualified
  when an image first binds the interrupt. Provider startup reads the enable,
  pending, and active bits of INTID 235 once and requires all three to be 0.

**Bundle 8** (`apps/board-bundles-dram/`) isolates its register sequence in
`sequence.c` without FreeRTOS or hardware dependencies so the host model runs
it directly. It checks gates first, reads nine NSI fields across ports 2, 14,
and 15 plus three `USB_PCIE` fields of port 13 (`MBUS_PMU_USB_PCIE` under
`CONFIG_ARCH_SUN60IW2` in `sunxi-nsi.h`), runs `a733_dram_priority()` in table
mode, and re-reads port 13. Every access is a single `DSB SY`-fenced 32-bit
operation timed by `CNTPCT`. A refused access (such as a full trace buffer)
terminates as a refused access rather than a readback mismatch. Written NSI
priorities persist until power removal.

**Bundles 20 to 24** (`apps/board-bundles-power/cpu-opp-step.c`, compiled with
`-DOPP_BUNDLE=n`) execute steps 1 and 3 to 5 of
[the top operating-point design](cpu-top-opp.md). Bundle 20 steps CPU-B from
1,014 to 1,404 MHz and back at 800 mV (speed bin `vf0400`) with cores 6 and 7
off and no PMIC writes. Bundle 21 steps DCDC3 to 1,050 mV and back with CPU-B
at 1,014 MHz. Bundle 22 raises CPU-L to 1,196 MHz and the DSU to 780 MHz at
800 mV. Bundle 23 raises CPU-B to 2,002 MHz at 1,050 mV with the DSU at
910 MHz and steps back. Bundle 24 raises CPU-L to 1,794 MHz at 1,000 mV and the
DSU to 1,274 MHz, ending its lifetime. Each bundle samples temperatures and all
CPU-L, DSU, and CPU-B clock registers beforehand and verifies full restoration
afterward. Admission refuses before any write (returning cleanly) if the board
is outside the `NORMAL` thermal level, outside `vf0400`, away from 800 mV on
DCDC3 or DCDC5, away from 1,014 MHz on CPU-B, or has a pattern or Low Frequency
Mode (LFM) enable set. Each enforces a 70 °C thermal cutoff (refusing before
writing, or stepping back down and returning `STOPPED` as a controlled outcome
after writing) and requires an approval file (`approval.json`) of schema
`cpu-operating-point-approval-v1`. Bundles 22 and 24 measure CPU0's rate with
bundle 4's PMU code, and bundles 20 to 24 reuse the base row's monitor and
platform objects.

## Lifetimes, runbooks and frozen sets

With `--lifetime`, a JSON descriptor specified the port, the current lifetime's
DDR record, its warm-return chain, and the ordered rows and external bundles
with their record directories. A row's gates came from its base and `after`
lists, external entries declared their own `after` lists, and `stop_if` named
earlier controlled outcomes that halted dependent rows. The tool refused any
order placing a dependent before its gate, populated every runbook's
`--warm-return` list, and wrote a top-level `runbook.md`. `--check-externals`
verified that external runbooks wrote record directories only under their own
stem.

Each prepared row received a `runbook.md` matching `docs/board-runbooks/`
(status, bundle files with SHA-256 hashes, host checks, numbered commands with
success text, timeouts, admission records, stop conditions, controlled outcomes
from `controlled.json`, and prerequisite rows).

A pass or listed controlled outcome formed a warm return. Any other status
(including the monitor's forced hang return status 2 and failed monitor cleanup
status 6) or a missing return caused the runner to quarantine the instance and
hold the port claim until power removal. A pre-launch refusal touched no device
and triggered no quarantine. A host timeout in `bundle-run.py` killed the
runner without writing a recovery file, which the operator treated as a
quarantine.

## Data flow and ownership

Owners built each image under `~/.cache/sunstoneos/build/<package>/`, and the
bundler built nothing. `checks/board-bundles-apps.py` builds the base image and
bundles 4, 6, 7, and 8 and writes `build.json` from the source tree outside
`~/.cache/sunstoneos` (because provider objects embed their compile directory).
Every linked object falls into one of three origins.

- An object from a previously passed board image (the rank 4/5 kernel check,
  bundle 2, or `rank-9-usb-v4/`), reused when the returning platform object
  matches, `monitor.c` instructions match, or a provider unit recompiles
  byte-identical.
- An object from the set's base image (`set-base`), namely the central kernel
  check with `monitor.c` compiled with the counter option. Bundle 4 links every
  base object except `checks/kernel.c`, and bundles 6 to 8 link its
  `platform.c`. Running the base first qualifies those objects on the board.
- A declared new unit (the bundle's own files, plus in bundles 6 and 7 the PMIC
  provider, its native adapter, its consumer, and the GPU resource adapter).

With `--usb`, `checks/board-bundles-apps.py` also records every object origin
for the native USB image built by `apps/usb-returning/build.py
--platform-build` and refuses any platform or provider object absent from a
passed image. In the retired `prepare-board-bundles.py`, four rules governed
preparation.

- **Read rows** wrote `WORDS.json` from the row table (each entry specifying an
  address plus either an ungated block or an earlier condition word with mask
  and value). Running `reader.plan()` refused a gate after its dependent, an
  out-of-range address, or unknown schema keys.
- **Returning rows** extended Monitor rows with prerequisite
  `supervised-ram-recovery`, runner `tools/check-a733-kernel.py`, computed
  queue timeout, equivalence base, and `controlled.json`. `validate_bundle()`
  checked object equivalence against the base and refused unexpected
  differences outside declared overlays. `set-base` objects had to match the
  base bundle prepared earlier in the same run.
- **Admission** accepted preparation return values matching the row's schema
  and row name, while row 10 remained `None` until its owner declared admission
  values.
- **Survey** invoked `tools/run-launch-survey.py` through
  `common/bundle-run.py` against `bootstrap-retention-20261024/survey-build`,
  requiring matching `host_sha256` and `source_sha256` before creating a run
  directory.

Because memory runs execute on one core and use nothing from rank 7, their
procedure required only ranks 1 to 6 and bundle 3.

## Interrupts, memory and synchronization

The bundler performed no polling, and Read bundles used no board interrupts.
Returning images took PPI 30 as their tick and the EL3 monitor's secure timer
as their deadline. Bundle 6 spun within a service step on `S_TWI0` byte phases
and bundle 7 spun up to 10 ms on PCK-600 status, both permitted by section 1.3
of the performance architecture before interrupt qualification. No image
accessed DRAM outside the 128 MiB mapped by `platform_init()`, and all bundles
ran on one core.

## Register sources and unproven sequences

| Sequence | Source | Status |
| --- | --- | --- |
| Oscillator word, gated on R_CCU `0x20c` | `ccu-sun60iw2-rtc.c`, `ccu-sun60iw2-r.c`, `sun60iw2p1.dtsi` | Board-read |
| CPU-L words, CPU PLL block without a bus gate | Pinned `ccu-sun60iw2-cpupll.c`; read by the mimus runtime ([mimus.md](../mimus.md)) | Board-read |
| Speed-bin, PLL_NPU and NPU clock words | [cpu-clock.md](../cpu-clock.md); [npu-platform.md](npu-platform.md) | First read |
| CCU `+0x580` to `+0x588` | Manual sections 4.1.6.74 to 4.1.6.76 | `+0x584` first read |
| R_CCU `0x1ac` bit 0 before PCK600 | `ccu-sun60iw2-r.c` | Board-read |
| PCK600 policy, status and command | `pck600_domains.c`; PCK-600 TRM `PPU_PWPR`, `PPU_PWSR` | First access |
| Delay row `+0xc00`-`+0xc10` | `pck600_domains.c` | **Unproven**: absent from the TRM |
| NSI port fields after domain 1 ON | `sunxi_set_nsi_qos_params` takes the master's domain first ([dram-bus-priority.md](dram-bus-priority.md)) | Port 2 follows that order; ports 14 and 15 **unproven**: their masters' domains are not identified |
| Counter controls | `apps/os/continue.S`; TF-A `0892ad4d` `arch.h` | Host-modeled |
| `TCR_EL1` switch with the MMU on; fault syndromes | Arm DDI 0487 | **Unproven**: not fetched in `checks/cpu-pmu-sources.json`, so no section is pinned |

## Qualified figures

| Item | Figure | Record |
| --- | --- | --- |
| Bundles 1 to 3 | passed on port 3-3 | `board-bundles-next-bundles-1-3-port-3-3` |
| Bundle 4 (counters, walk, WFI) | ran on port 3-3 | `board-bundles-next-bundle-4` |
| Bundle 6 (PMIC step bound) | passed with median 1,243 permille | `board-bundles-next-bundle-6` |
| Bundles 7 and 8 | ran on port 3-3 | `board-bundles-next-bundles-7-8` |
| Bundles 20 to 24 | passed on port 3-3 | `board-bundles-next-cpu-operating-point-steps` |
| Bundle 28 | passed on port 3-1 | `board-bundles-next-gpu-rows` |
| Offline budgets and image models | host results | `board-bundles-next-budgets-and-models` |

## Open work

1. Rank 7 and rank 8 gating items include counters and a deliberate fault on an
   A76 core, `WFI` across all eight cores with Software Generated Interrupt
   (SGI) 0 wake-ups and EL0 `WFI` enable, core-6 walk A/B, the cached launch
   dirty-line experiment, tasks on cores 6 and 7 after a Read bundle of CPU-B
   and DSU PLL and mux words, PMIC selectors after `PSCI CPU_ON`, the DRAM
   latency window with eight cores and a display, the three Terminal rows of
   the integrated OS image, and the arbiter row.
2. Run a Read bundle of CPU-B and DSU PLL and mux words alongside bundle 3's
   CPU-L words on the next port 3-3 lifetime so walk runs carry all three
   rates.
3. Run the core-0 workload A/B from [cpu-table-walks.md](cpu-table-walks.md)
   with `ITLB_WALK` during GPU, NPU, and recognizer inference. Domain 4 ON binds
   to row 10 once NPU startup requests it through the owner.
4. Run A76 operating-point steps A1 to A3 and the DCDC3 selector write from
   [cpu-a76-dvfs.md](cpu-a76-dvfs.md) on a board with ranks 7 and 8 passed and
   record B1 present, using an approval file of schema
   `a733-os-cpu-clock-approval-v1` (the user approved the physical clock and
   voltage changes).
5. Obtain user approval for remaining CPU clock raises, DCDC5 voltage changes,
   repeated domain 5 ON/OFF cycles (requiring DCDC4), WDT0 expiry with fault
   retention from microSD, and intentional GPU and NPU hangs. Memory rows run
   in their own lifetime after a cold DDR start and bundle 3 alone because
   domain 1 and NSI writes persist until power removal.
6. For the 12 GiB OS memory map, `a733_dram_decode_check()` returns 0 until a
   register source is confirmed via a host trace of `boot0`'s DRAM controller
   and firewall writes, a Read bundle, and the memory qualification chain
   (`platform/a733-smp-cached/memory.c`).
7. Camera captures below and above 4 GiB, NVMe for PCIe inbound width, and a
   display require physical accessories.
8. Row 10 needs `COMPLETION_COUNTS` in its runner and admission values from its
   owner. Acceptance of one interleaved walk image by the table-walk owner
   remains open.

## Left out

- **The xHCI `HCCPARAMS1.AC64` read.** Accessing it touches a USB controller.
- **Board contact.** The bundler never submitted, claimed, or executed a
  runner.
