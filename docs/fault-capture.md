# Fault capture

**Status: implemented in the integrated OS image ([os-image.md](os-image.md))
and in the single-core images' exception line, with passing host and
instruction-model checks.** No board run has exercised the DRAM fault slots,
and DRAM retention of those slots across a watchdog reset remains unproven.

The integrated OS image records why each CPU core stopped. Whenever any of the
eight cores enters the Exception Level 3 (EL3) fault handler, it sets its
pending byte so the supervisor stops renewing the hardware watchdogs. For an
Exception Level 1 (EL1) fault or deliberate exit, EL3 also writes a 128-byte
record into that core's reserved slot. On the next boot, EL3 copies all valid
slots and any retained previous result into a 1,160-byte report that USB0
serves on request. The reboot path is documented in [reset.md](reset.md), and
the design and instruction budgets are in
[designs/cpu-fault-reset.md](designs/cpu-fault-reset.md).

## Entry, pending byte and capture

Defining `SUNSTONE_A733_FAULT_PAGE` (set only by `cmake/a733-os.cmake`) enables
the retained per-core slots. Other cached images share the same synchronous
exception vector without retained slots.

1. **Marker.** Every EL1 exception vector entry in the cold and runtime tables
   sets `x2 = 0x100 | slot` before branching to `a733_cached_cold_fault`, which
   issues a Secure Monitor Call (`SMC`) into EL3. Synchronous exceptions in the
   runtime table derive `slot` from `SPSR_EL1.M` (`8` for EL0t, `0` for EL1t
   where storage tasks run on `SP_EL0`, and `4` for EL1h). Deliberate exits
   through `a733_cached_smc` and `a733_cached_el1_fault` set `x2 = 0`. Bit 8
   therefore distinguishes a hardware exception vector from a deliberate exit
   regardless of the status value passed in `x0`.
2. **Pending byte.** `a733_cached_el3_fault` decodes `MPIDR_EL1` and writes `1`
   to byte `core` of the EL1 `.bss` word `a733_fault_pending`, followed by
   `DSB SY`. That store executes six instructions after decoding, before state
   and core validation, so it fires even on an EL3 exception, a failed check,
   or a second entry on the same core. An unrecognized `MPIDR_EL1` writes
   byte `0`.
3. **Capture.** For a validated `SMC` from EL1, the stackless leaf
   `a733_fault_capture` ([platform/a733/fault.S](../platform/a733/fault.S))
   writes the core's 128-byte slot before the handler publishes its EL3 record
   and parks in `WFE`. The leaf writes an open marker (`A733FLT0`), words 2–15,
   a `CRC32C` checksum, `DMB OSHST`, the final magic (`A733FLT1`), and
   `DSB SY`.

When capturing a vector fault, EL3 reads `pxCurrentTCBs[core]` and the 16-byte
FreeRTOS task name through its Nonsecure write-back alias of image RAM. It
accepts a Task Control Block (TCB) pointer only when nonzero and 8-byte
aligned, and reads the name only when all 16 bytes lie inside
`0x41200000`–`0x42000000`. The FreeRTOS kernel exports the name offset as
`a733_fault_task_name_offset` and asserts 8-byte alignment.

## Synchronous faults do not require a working EL1 stack

The runtime synchronous exception vector classifies the exception before
touching the interrupted stack, so a translation or alignment fault caused by
an invalid stack pointer still reaches the stackless EL3 capture path without
triggering a nested fault on the first push.

With interrupts masked at exception entry, the vector temporarily saves `x16`
in `TPIDR_EL1`. Because `TPIDR_EL1` normally stores only the validated core
index (which can be recomputed from `MPIDR_EL1` affinity level 1), a Supervisor
Call (`SVC`) restores `x16`, saves registers on the stack, and restores the
core index before dispatching. A fatal exception never returns, and EL3 derives
the core index directly from `MPIDR_EL1`. This requires no emergency stack and
no extra memory reservation.

The [Arm Cortex-A55 r2p0 manual](https://documentation-service.arm.com/static/5e7e09f6a3736a0d2e862d2f),
revision `100442_0200_00_en`, section B2, defines `TPIDR_EL1` as a software
thread-ID register. The pinned
[Linux v6.17 entry code](https://github.com/torvalds/linux/blob/e5f0a698b34ed76002dc5cff3804a61c80233a7a/arch/arm64/kernel/entry.S)
similarly uses thread-ID registers as scratch space on its stack-overflow path.
Because SunstoneOS needs terminal capture only, it reuses its stackless EL3
report path directly.

The design budget is zero EL1 data accesses on a synchronous fault and at most
eight extra instructions on an `SVC`. The linked OS image takes 94 instructions
from vector entry to `SVC` dispatch (versus 89 before), keeping the same four
loads and four stores and adding no lock, barrier, translation, copy, or wait.
The interrupt vector and idle hook are unchanged.

The host [fault model](../checks/fault-capture.py) exercises unmapped and
misaligned stack pointers across all eight cores from both EL1h and EL0
vectors. All 32 fault cases capture the original syndrome, return address, and
fault address with zero EL1 data accesses, and 32 additional cases confirm full
register, stack-pointer, and core-index preservation across normal `SVC` and
exit paths. The observer image passes 48 cases including private `SVC 120`, and
the existing 72 park/capture cases and eight-core scheduler model pass. The
earlier image failed the unmapped-stack case on its first stack store.
Evidence, image identities, instruction counts, and source pins are stored
under `~/.cache/sunstoneos/build/cpu-runtime-robustness-1024/`.

These host checks model exception entry and system registers only and do not
establish physical eight-core scheduling, A55/A76 cache coherence, all-core
idle wake-up, slot retention across reset, or cleanup after active peripheral
interrupts. A stalled bus transaction can still block capture.

Runtime CPU power management remains partial. Idle uses Wait For Interrupt
(`WFI`) with caches powered, while runtime core hotplug, retention, and
cluster power-down are unimplemented. The [clock driver](cpu-clock.md) supports
the pinned 26 MHz operating-point tables up to 1,794 MHz on the Cortex-A55
cluster and 2,002 MHz on the Cortex-A76 cluster where the speed bin permits,
keeping the inherited rail floor and shared A55/DynamIQ Shared Unit (DSU) rail
constraints. Thermal throttling caps frequency at 1,014 MHz (800 mV in every
bin). At startup, [apps/os/cpu.c](../apps/os/cpu.c) raises each cluster to its
speed bin's top operating point (`a733_cpu_clock_top`).

## Slot layout

Eight 128-byte slots occupy `0x42001000`–`0x42001400` inside the 16 KiB
retained `.result` reservation. EL3 maps that page as Secure Device memory and
EL1 has no mapping for it, so every slot access is an aligned 64-bit load or
store requiring no cache maintenance. [a733_fault.h](../include/a733_fault.h)
defines `struct a733_fault_record`.

| Word | Field |
| --- | --- |
| 0 | `A733FLT1` (`0x31544c4633333741`) once complete, or `A733FLT0` while capture runs |
| 1 | `CRC32C` of words 2..15 (initial value and final XOR `0xffffffff`) |
| 2 | Kind in bits 0–7 (`1` vector fault, `2` deliberate exit), vector slot in bits 8–15, core in bits 16–23 |
| 3, 4 | Status and detail (`x0` and `x1` of the `SMC`, giving status `4` and `ESR_EL1` for a vector fault) |
| 5, 6 | `CNTPCT_EL0` at capture and the contract epoch |
| 7..10 | `ESR_EL1`, `ELR_EL1`, `FAR_EL1`, `SPSR_EL1` (vector fault only) |
| 11 | `pxCurrentTCBs[core]` (vector fault only) |
| 12, 13 | First 16 bytes of the task name (vector fault only) |
| 14, 15 | Zero |

Because each core parks after recording its first fault, each slot stores at
most one record per boot, ordered across cores by word 5 (`CNTPCT_EL0`).

## Previous-boot report

`a733_cached_prepare` invokes `a733_fault_boot` once on core 0 at EL3 with
translation off, before publishing image RAM to secondary cores. Using aligned
64-bit volatile accesses only, it populates `a733_fault_previous`
(`struct a733_fault_report`, 1,160 bytes) and then zeroes all eight slots.

- **Header word (bytes 0–7).** Magic `FLT1` (`0x31544c46`) in bits 0–31, the
  valid-slot mask in bits 32–39, the incomplete-slot mask (open marker without
  a complete record) in bits 40–47, and bit 48 set when the previous result was
  copied.
- **Previous result (bytes 8–135).** Copied from words 24–39 of stage 2's
  report at `0x47008200` only when that report holds stage 2's magic and status
  6 (`ENTERED`).
- **Eight slots (bytes 136–1159).** Each slot copied if its magic and `CRC32C`
  match, or zeroed otherwise.

On USB0 (`apps/os/usb0.c`), sending a 16-byte `struct ss_host_request` with
`op = 5` and `flags`, `count`, `offset`, and `argument` all zero returns the
1,160-byte report directly with no 64-byte frame header. Decode a saved file on
the host with [tools/fault-decode.py](../tools/fault-decode.py):

```sh
python3 tools/fault-decode.py report.bin
```

On the host, `fetch()` in [tools/fault-report.py](../tools/fault-report.py)
performs that exchange once on an already-claimed device (and also supports
USB0 operation 6 for the 104-byte NPU report). It reads until `size` bytes
arrive (requesting the remaining length rounded up to 512 bytes), passes a
read-only `memoryview` to the caller's `retain()`, and returns it. Any empty
fragment, excess byte, identity mismatch, expired deadline, or transport error
raises immediately with no retry. The module opens no USB device and has no
command-line interface. The external supervised launcher
[check-a733-os-supervised.py](https://github.com/pedapudi/mimus/blob/port/sunstoneos-split/sunstoneos/tools/check-a733-os-supervised.py)
invokes it under `--fault-report` before result capture, saving
`fault-report.bin` and `fault-report.json`, and refuses `--fault-report` before
touching USB if the frozen ELF lacks `a733_fault_previous`.

## Single-core images

Single-core returning images keep their FEL result buffer without using the
retained slots. `platform_exception` in
[platform/a733/platform.c](../platform/a733/platform.c) populates a local
`struct a733_fault_record` with vector slot `0xff` (unknown) and formats one
log line via `a733_fault_line`:

```
FAIL exception core=0 ESR=0x... ELR=0x... FAR=0x... SPSR=0x... task=NAME
```

The formatted line is at most 137 characters (including `SPSR_EL1`, core
number, and task name), reading the task name only when all 16 bytes lie inside
`0x41000000`–`0x42000000`. Its `#include` lines sit directly above
`platform_exception` so patch overlays on `platform.c` keep matching context.

## Checks

- `checks/fault-capture.py --image OS.elf [--baseline OLD.elf] --output DIR`
  runs the linked image in Unicorn with modeled system registers across nine
  entries per core (five faults covering EL1h, EL0, EL1t, a direct runtime
  fault vector, and a cold vector, plus a deliberate exit with stale `x2 =
  0x1ff`, an EL3-origin exception, a failed state check, and an invalid
  `MPIDR_EL1`). It verifies pending-byte stores, slot decoding, memory-write
  bounds, instruction budgets, `a733_fault_boot` across valid, incomplete,
  corrupt, and empty slots, supervisor load disassembly, and parity between
  `a733_fault_line()` and `tools/fault-decode.py`.
- `checks/reset-latency.py` is documented in [reset.md](reset.md).
- `checks/fault-report.py --output DIR` tests `fetch()` against a modeled
  device whose operation 5 validation rules are parsed directly from
  `apps/os/usb0.c` and that replies in 1-, 29-, and 512-byte fragments. It
  verifies byte-for-byte output, request framing, refusals on stopped devices,
  extra bytes, empty fragments, identity changes, and deadlines, and confirms
  that `tools/fault-report.py` imports no USB library and has no command-line
  interface.

Both resident and supervised radio images pass these host checks, and
measurements against the merge base live in
[designs/cpu-fault-reset.md](designs/cpu-fault-reset.md).

## Board evidence still required

1. Confirm that the eight slots survive a WDT0 reset and `boot0`'s DRAM
   initialization with valid `CRC32C` checksums (stage 2's copy of the previous
   result depends on the same DRAM retention).
2. Confirm that an unmapped load in a test task produces the expected
   `ESR_EL1`, `ELR_EL1`, and `FAR_EL1` once on a Cortex-A55 core and once on a
   Cortex-A76 core.
3. Confirm that USB0 operation 5 returns the 1,160-byte report on the boot
   following the fault.

That `SMC` preserves `x2` and the four EL1 exception registers, and that byte
stores are single-copy atomic, come from the unpinned Arm Architecture
Reference Manual (DDI 0487).
