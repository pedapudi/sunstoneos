<a id="a733-recovery-and-first-code-execution"></a>

# Boot SunstoneOS on the A733

| Entry path | What starts the OS | Evidence |
| --- | --- | --- |
| Autonomous microSD | The ROM loads the first stage from SD0. Its recovery gate admits power-up and the pinned boot0 initializes DRAM and loads stage 2 from TOC1. Stage 2 loads an eligible slot. | An owner power cycle on port 3-3 booted a finite application and returned its result to FEL, the ROM's USB loader, with an earlier slot format. |
| Runner-requested microSD | The runner writes the gate's one-shot boot request and issues a software system reset. The ROM and card then load the image through the same boot0 and stage 2. | Both ports have booted a finite application this way. Port 3-3 has also entered the OS with the image-only sparse slots and version 3 handoff. |
| Supervised RAM | The runner reaches FEL, prepares DRAM, uploads the image and starts the OS through its bench launcher. | The [board runner](board-runner.md) defines admission, watchdog supervision and recovery. Subsystem evidence records identify the image and result of each run. |
| QEMU | A virtual board starts the OS with a bench contract and a FAT32 image in RAM. | The [QEMU boot check](status/qemu-os-boot.md) exercises OS startup and fault handling in software. |

The [card recovery design](designs/card-boot.md) and its evidence records
identify the images and outcomes for the two microSD paths. Neither current
board has populated eMMC or UFS.

<a id="standalone-microsd-boot-remains-unimplemented"></a>

## The card's first stage hands off to a SunstoneOS loader

The [card packaging tools](microsd-boot-package.md) place boot0 at byte 8,192
and its TOC1 package at byte 16,793,600. The first stage adds a recovery gate
that runs before boot0. A variant can restore admitted DRAM training records
from [reserved card extents](designs/dram-training-restore.md#card-training-records-have-reserved-extents).
Boot0 trains DRAM if pre-admission declines restore. Boot0 then copies the
sole SunstoneOS monitor from TOC1 and requests an AArch64 reset to its entry.
The package omits U-Boot, the vendor monitor and the SCP payload. The loader
checks remote-writer ownership before accessing the slot or entering the OS.

The `a733-stage2` build in [CMake](../cmake/a733-standalone-boot.cmake) wraps
the [cold EL3 entry](cold-entry.md) around a read-only SD loader. Its entry
branch skips a header that boot0 edits. The word at offset `0x2c` is the
monitor's load address before boot0 copies it and the DRAM size in MiB
afterwards. The link script reserves `0x47000000..0x47400000` for stage 2
and its working state. The [slot format](boot-slots.md) defines selection, digest
verification and the OS contract. The OS checks that contract's build ID
and watchdog state before it starts FreeRTOS. The microSD layout and boot0
depend on the A733 ROM, board DRAM configuration and SD0 wiring.

The current image-only loader has run on port 3-3 under runner-requested
microSD boot. The [boot timeline](designs/card-boot.md#the-boot-timeline-records-each-handover)
gives measured reset-to-milestone times for that path. Qualify the current
image and loader on a loss-of-RTC-power boot and prove fallback with the
known-good slot kept intact. Use the [approved backup and write scope](goal.md)
for both cards.

## SRAM probe result

The original board answered FEL identity requests with A733 SoC ID `0x1903`
and protocol version 1. A probe at `0x52000` executed in AArch32 supervisor
mode on Cortex-A55 r2p0, affinity `0x81000000`, with translation and data
cache off and instruction cache on. It returned to FEL and the saved SRAM
matched on readback. Code reloaded at a used address needs explicit
instruction-cache invalidation. The [recovery gate design](designs/card-fel-recovery.md)
covers the ROM entry state and the runner's handling of FEL.

## DDR initialization and RAM transfer

For supervised runs, the [RAM wrapper](../boot/a733/ddr-entry.S) calls power
and clock setup and DRAM training functions from the pinned boot0. It replaces
UART output with a bounded SRAM log and preserves the live FEL code it
overlaps. The wrapper neither loads the TOC1 package nor writes the card.
The original board reported 12,288 MiB of LPDDR5 after training and returned
distinct 4 KiB patterns from `0x41000000` and `0x42000000`. The reported
capacity and training frequencies require the separate
[memory qualification](status/memory-dma.md).

The [runner](board-runner.md) owns live identity, DRAM preparation and recovery.
Its loader selects a recorded restore by board SID where available and has
a full-training path. The [restore runbook](board-runbooks/dram-restore-records.md)
defines the record and fallback conditions. FEL restore and the optional
[boot0 card hook](designs/dram-training-restore.md#card-training-records-have-reserved-extents)
are separate paths.

## AArch64 entry and return to FEL

A RAM probe on the original board entered AArch64 EL3 with translation and
caches off. It requested a reset to the ROM's forced-FEL entry at `0x20`,
and its DRAM result was readable after USB re-enumeration. The counter
advanced with `CNTFRQ_EL0` still zero. Firmware must declare the platform's
24 MHz counter frequency before the OS uses it. The [card recovery design](designs/card-boot.md)
defines which resets pass through the first stage and how the watchdog and
gate return a card boot to FEL.

## EL1 handoff and automatic reconnect access

The [physical kernel check](a733-kernel.md) covers the nonsecure EL1 handoff,
timer access and the FreeRTOS entry. The [bench launcher](../apps/os/bench-launch.c)
provides the version 3 contract, including the host-armed four-second watchdog
and any RAM volume. The card loader instead names the gate's sixteen-second
watchdog and the OS mounts the card's FAT32 volume. Device permissions apply
to the new USB node after reset. The [runner](board-runner.md) admits the next
instance and records the prior boot's outcome.
