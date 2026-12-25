# Cold entry captures the bootloader handoff

The SunstoneOS monitor entry in [cold-entry.S](../boot/a733/cold-entry.S)
implements the first AArch64 Exception Level 3 (EL3) boundary after Allwinner's
`boot0` first-stage loader finishes initializing DRAM. It branches past
`boot0`'s 264-byte mutable header, validates the primary CPU state, installs a
private EL3 exception table, and writes a 512-byte report into DRAM. When
assembled standalone (without `A733_COLD_STAGE2`), it then parks without
starting FreeRTOS or loading an OS image. No board has executed that
recorder-only build, and its evidence comes from host instruction models and
ordinary-file packaging. When assembled with `A733_COLD_STAGE2`, it continues
into the active stage-2 slot loader described below.

Before touching any stack or data memory, the entry requires EL3
(`CurrentEL == 12`), primary CPU affinity zero (`MPIDR_EL1`), an Arm Cortex-A55
part number (`MIDR_EL1`), little-endian execution, and the Memory Management
Unit (MMU) plus both caches disabled (`SCTLR_EL3` checked against
`A733_ENTRY_SCTLR_REJECT` in `include/a733_cpu_entry.h`). If any check fails,
the entry parks immediately in a `WFE` loop without writing memory and without
attempting to repair an unknown cache state.

After those register checks pass, the entry installs its private EL3 vector
table (`a733_cold_vectors`) and zeroes its 512-byte report at `0x47008000`. It
records CPU identity, control registers, system counter frequency and value,
the reset vector base (`RVBAR_EL3`), and all 264 bytes of `boot0`'s header. It
then checks header metadata, requiring the `"monitor\0"` signature, zero U-Boot
and OP-TEE pointers, and a replaced DRAM size word at offset `0x2c` of at least
128 MiB (refusing the unmodified `0x47000000` load address). These metadata
checks confirm the loader handoff format and leave usable memory capacity,
exclusive DRAM ownership, and remote-processor exclusion to later checks.
`CNTFRQ_EL0` is recorded even when zero, so no timing qualification is inferred
from the report alone.

The report writes its magic word last, after a full data synchronization
barrier (`DSB SY`). Status 1 means entry state was captured and metadata passed,
status 2 means metadata was refused, and status 3 records an EL3 exception. For
status 3, only the report header and exception registers are valid because the
fault may have occurred before the ordinary register snapshot ran. Exception
capture cannot recover an unresponsive bus transaction. The standalone recorder
performs no peripheral access, CPU power write, reset request, or automatic
retry.

| Report offset | Contents |
| --- | --- |
| `0..31` | Magic `0x41533733434f4c44`, version 1, size 512, status (each a 64-bit word) |
| `40..103` | `CurrentEL`, `MIDR_EL1`, `MPIDR_EL1`, `SCTLR_EL3`, `SCR_EL3`, `CNTFRQ_EL0`, `CNTPCT_EL0`, `RVBAR_EL3` |
| `104` | Captured header length (264) |
| `128..167` | Exception `ESR_EL3`, `FAR_EL3`, `ELR_EL3`, `SPSR_EL3`, and vector slot (0..15) |
| `192..455` | `boot0`-mutated monitor header |

The flat image loads at `0x47000000`. Its private report stays inside the
reserved 4 MiB monitor region (`0x47000000..0x47400000`), outside the
application and device memory pools. The linker script (`boot/a733/cold-entry.ld`)
constrains executable bytes to end at or before `0x47008000`. The raw monitor
file holds `0x47000000` at header offset `0x2c`, and `boot0` replaces that word
with the DRAM size in MiB before entry. Entering the unmodified raw file
therefore fails the metadata check with status 2.

```sh
python3 tools/prepare-cold-entry.py --output /ordinary/path/new-build
```

`tools/prepare-cold-entry.py` creates a new directory containing the native
ELF, flat `monitor.bin`, source and output SHA-256 hashes (`build.json`), and
`input.json` for the [microSD container packager](microsd-boot-package.md). The
packager writes an ordinary file on the host, and neither tool opens a physical
card. A container built from `prepare-cold-entry.py` holds only the entry
recorder.

Host evidence for the recorder build is under
`~/.cache/sunstoneos/evidence/cold-entry-20261020/`. The 4,164-byte monitor has
SHA-256 `8aaac1fa719eea8d3ddd161566a74dd9d962ead7768da347e49538e0f383c760`, and
the native ELF has SHA-256
`d274456709da2623cfa907ebdc716613f07cf7b91cbef666b07d0d8295370d5e`. One
invocation of the vendor packer produced the 20 MiB ordinary container
`60561dc7f3a9111749b7935330ac7aaa8bf0f6e2e4f5b44a60b3d06a0fa697c8`.

A retired host check recorded in [cold-entry.jsonl](evidence/cold-entry.jsonl)
(`cold-entry-cache-wrapper`) fed the actual payload to the pinned `boot0`
parser and executed its main tail from `0x5e34c`, including the counter delay
and cleanup at `0x48e8c`. The observed instructions cleared translation and
cache controls and requested instruction-cache and branch-predictor
invalidation before the AArch64 reset request. That observation covers the
instruction sequence only and leaves data-cache cleaning, system-cache
visibility, and physical reset behavior to separate verification.

Eight native host instruction-model cases cover the normal snapshot, wrong
privilege level, wrong core, enabled data cache, wrong CPU model, unexpected
OP-TEE pointer, unchanged loadword, and exception capture. They execute the
linked instructions with modeled system registers, and the exception case
enters an actual vector directly. The AArch64 reset-state fixture is
independent of the AArch32 cleanup model, and passing predecessor and entry
models does not establish physical reset semantics.

## The stage-2 build continues into the slot loader

Assembling `boot/a733/cold-entry.S` with `A733_COLD_STAGE2` produces the active
stage-2 monitor, built by
[cmake/a733-standalone-boot.cmake](../cmake/a733-standalone-boot.cmake) as
`a733-stage2` (alongside the `a733-stage2-armed-stop` and
`a733-stage2-expiry-stop` stop variants). It keeps the header, entry checks,
vector table, and 512-byte report described above, and adds two stage-2
extensions inside `cold-entry.S`. First, it embeds the 8-byte `SSAU0001` marker
at offset `0x108` right after `boot0`'s mutable header so the card planner can
confirm 8 MiB allocation-unit support. Second, if an EL3 exception fires, the
handler copies `0x0c0e0000 | vector` plus the low 32 bits of `ESR_EL3`,
`ELR_EL3`, and `FAR_EL3` into Real-Time Clock (RTC) words
`0x07090110..0x0709011c` so the fault record survives a watchdog reset.

Only status 1 continues past the cold report. The monitor loads its stack
pointer (`a733_stage2_stack_top`), zeroes its `.bss` storage following the cold
report, and calls `a733_stage2_main` in the [boot-slot loader](boot-slots.md).
Status 2, status 3, and any EL3 exception inside the loader publish the cold
report and park. The standalone recorder built by `tools/prepare-cold-entry.py`
remains unchanged without `A733_COLD_STAGE2`.

In the current stage-2 loader, `a733_stage2_main` verifies remote-writer
exclusion, acquires static OFF ownership of secondary cores 1 through 7,
admits `boot0`'s SD0 controller state, loads and hashes the newest valid slot,
writes the version 3 OS contract, and enters the OS image when the boot gate's
cold record or the slot's autonomous-boot flag permits entry. Both ports 3-1
and 3-3 have entered the OS through this stage-2 loader under runner-requested
microSD boot. See [boot.md](boot.md) and
[boot/a733/stage2/README.md](../boot/a733/stage2/README.md) for current board
status and host checks.

## The parser cleans CPU caches before returning

The pinned `boot0` parser enables the data cache through `0x49066` before
copying package items. On successful return it calls `0x49074`, which runs the
set/way clean-and-invalidate loop at `0x47b80` before clearing the data-cache
enable bit. The loop reads cache levels and geometry, skips instruction-only
levels, restores the cache selector to zero, and executes `DSB ST` followed by
`ISB`. The separate main-tail cleanup at `0x48e8c` runs afterward.

The retired host check recorded in [cold-entry.jsonl](evidence/cold-entry.jsonl)
(`cold-entry-cache-wrapper`) executed both actual cache wrappers, including
their Thumb-to-Arm transition, against a synthetic cache hierarchy and observed
all 20 expected set/way operations before the barrier and cache disable. System
registers, cache effects, and the delay were modeled in software.

Evidence for that check is under
`~/.cache/sunstoneos/evidence/cold-boot-cache-20261020/`. It establishes the
pinned instruction sequence in a host model, leaving physical cache geometry,
security domains, system-cache coverage, and completion of prior Direct Memory
Access (DMA) to hardware verification. No bootloader or monitor binary was
modified to produce that evidence.

## Remote-processor exclusion needs the effective A733 register map

The A733 manual identifies an E902 RISC-V management-core configuration block
at `0x07032000` (sections 5.2.3 and 5.2.4.8), and the shipped vendor monitor
uses that same address. Its instructions at `0x4800af54..0x4800af9c` perform
four writes.

| Address | Operation in the shipped monitor |
| --- | --- |
| `0x0701021c` | Write `0x10003` to the RISC-V configuration reset and bus gates |
| `0x07032204` | Write the E902 entry address `0x40004000` |
| `0x07050008` | Preserve other fields and set bit 0 |
| `0x07010210` | Preserve other fields and enable clock bit 31 |

The manual documents the first, second, and fourth registers. The role of
`0x07050008` bit 0 in starting the core is inferred from the instruction
sequence, and its reset and outstanding-transaction semantics remain
unresolved. Reversing those writes would not prove a safe shutdown or memory
drain.

The published U-Boot directory `drivers/riscv/sun60iw2` defines a different
configuration base (`0x07130000`) and different clock and reset offsets. Its
directory name does not make those definitions valid for the A733 board, so
cold-start ownership uses the A733 manual and effective vendor monitor
evidence instead.

The [source pins](../sources.lock.json) identify manual revision
`d0dc4d615be00b76e3a0818d0818eff8f69ffa15`, U-Boot revision
`b791be842935b27268ae3d00e943a9075495f30a`, and the shipped monitor. The
monitor hash and execution location are documented in
[CPU startup](cpu-start.md#published-firmware-corroborates-the-register-sequence).
The local `remote-source-assessment.json` and `monitor-e902-start.txt` records
preserve the compared file hashes, exact instructions, and unresolved
requirement. This assessment adds no Memory-Mapped I/O (MMIO) access to the
standalone cold-entry recorder.

[Remote-writer exclusion](remote-writers.md) records which bus masters the
board ROM and `boot0` start and provides the read-only check used by stage 2.
`boot0` copies an `scp` item to DRAM without starting the E902, and neither
`boot0` nor the board ROM contains a literal address for the E902 start
registers. The check accepts the E902 only when all five start bits read clear,
covering the RISC-V bus gates and configuration reset (bits 0, 1, and 16 of
`0x0701021c`), the clock enable (bit 31 of `0x07010210`), and bit 0 of the
CPUIDLE word at `0x07050008`. Other bits of those registers are unchecked, and
the checker never reads the gated block at `0x07032000`. The A733 datasheet
excludes OR100 from the processor inventory, leaving historical bit 1 reserved.
Because the Crypto Engine (CE) resets can be released by the ROM, the generic
checker marks CE unproven while stage 2 (`boot/a733/stage2/admission.c`)
accepts the audited nonsecure SD0 predecessor contract after verifying the
Security ID (SID), eGON header, and boot media words. See the
[applicability and CE audit](remote-writers.md#device-applicability-excludes-or100-ce-requires-predecessor-accounting).

## The EL1 tables need a Nonsecure dirty-line experiment

**Status: specified, not yet run on a board.** The cached OS images walk their
EL1 translation tables through the data caches
([CPU coherence](cpu-coherence.md#el1-table-walks-read-descriptors-through-the-data-caches)).
Core 0 builds those tables at EL3 with the MMU off, which writes to the Secure
physical address space after removing Secure cache lines over them. Each core
then cleans and invalidates the two EL1 table pages with `DC CIVAC` in the
Nonsecure address space before its first table walk. On the Cortex-A55, both
`DC IVAC` and `DC CIVAC` clean a dirty cache line before invalidating it
(Technical Reference Manual `100442_0200_00`, section A6.2.4). A Nonsecure
dirty cache line left over a table page by a bootloader or an earlier image
would therefore be written back over the newly built descriptors. The per-core
table checksum catches that corruption and halts the core before enabling
translation, producing a bounded failure on every boot. The experiment must
confirm that no such dirty Nonsecure line exists at entry.

The experiment applies to every launch path that starts a cached OS image,
including supervised USB launch and microSD stage-2 launch. On core 0 at EL3
with the MMU off, the experiment performs three steps.

1. Fill the five table pages at `0x421f0000`–`0x421f5000` with a known pattern
   through the Secure physical alias.
2. Clean the same five pages with `DC CVAC` through the Nonsecure physical
   alias, using a temporary EL3 mapping of that Nonsecure alias.
3. Read the pages back through the Secure alias and record the address and
   value of every word that differs from the written pattern.

The experiment passes when no word changes across three cold boots per launch
path. Any changed word means the Nonsecure flush must run before the first
descriptor write, which requires an EL3 mapping of the Nonsecure alias while
the tables are built. Images with the table checksum can safely run on the
board before this experiment because a dirty line stops the entering core at
the checksum check before any translation register is written. The experiment
is scheduled as the first run of the first board session that qualifies them.
