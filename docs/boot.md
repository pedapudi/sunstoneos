<a id="a733-recovery-and-first-code-execution"></a>

# Boot SunstoneOS on the A733

On the Allwinner A733, the built-in Boot Read-Only Memory (ROM) starts core 0
in AArch32 supervisor mode. Depending on the [BOOT pad](board-wiring.md), recovery flags,
and microSD contents, the ROM either enters FEL (its USB recovery loader) or
reads the first-stage loader (`boot0`) from microSD controller 0 (SD0). Every
SunstoneOS boot reaches the same unified OS image at AArch64 Exception Level 3
(EL3), verifies a version 3 launch contract, and then transitions to FreeRTOS
at nonsecure Exception Level 1 (EL1).

| Entry path | What starts the OS | Evidence |
| --- | --- | --- |
| Autonomous microSD | The ROM loads the first stage from SD0. Its recovery gate admits power-up, and the pinned `boot0` initializes DRAM and loads stage 2 from the Table of Contents 1 (TOC1) package. Stage 2 loads an eligible slot. | An owner power cycle on port 3-3 booted a finite application and returned its result to FEL using an earlier slot format. |
| Runner-requested microSD | The host runner writes the gate's one-shot boot request and issues a software system reset. The ROM and card then load the image through `boot0` and stage 2. | Both ports have booted a finite application this way. Port 3-3 booted the image-only sparse six-extent slots with a version 3 contract, and port 3-1 booted [both `ssh-shell` slots](status/storage.md) over the same path. |
| Supervised RAM | The host runner connects over FEL, initializes DRAM, uploads the OS image and contract, and starts the OS through the SRAM bench launcher. | The [board runner](board-runner.md) defines admission, watchdog supervision, and recovery. Subsystem evidence records identify the image and result of each board run. |
| QEMU | A virtual board starts the OS with a bench contract and a FAT32 filesystem image in RAM. | The [QEMU boot check](status/qemu-os-boot.md) exercises OS startup and fault handling on the host. |

The [card recovery design](designs/card-boot.md) and its evidence records
identify the images and outcomes for both microSD paths. Neither Orange Pi Zero
3W board in use has populated eMMC or UFS storage.

<a id="standalone-microsd-boot-remains-unimplemented"></a>

## The card's first stage hands off to a SunstoneOS loader

The [card packaging tools](microsd-boot-package.md) place `boot0` at byte 8,192
(sector 16) and its TOC1 package at byte 16,793,600 (sector 32,800). The first
stage prepends a recovery gate that runs before `boot0`. A card-restore variant
can reload previously admitted DRAM training records from
[reserved card extents](designs/dram-training-restore.md#card-training-records-have-reserved-extents),
and `boot0` falls back to full DRAM training when pre-admission declines
restore. Once DRAM is ready, `boot0` copies the sole SunstoneOS monitor from
TOC1 into DRAM and warm-resets core 0 into AArch64 EL3 at the monitor's entry.
The package omits U-Boot, the vendor monitor, and the System Control Processor
(SCP) payload. Stage 2 verifies remote-writer and secondary-CPU ownership
before touching the card or entering the OS.

The `a733-stage2` build in [CMake](../cmake/a733-standalone-boot.cmake) wraps
the [cold EL3 entry](cold-entry.md) around a read-only SD loader. Its entry
branch skips a 264-byte header that `boot0` edits in place. The 32-bit word at
offset `0x2c` holds the monitor's load address (`0x47000000`) in the stored
file, and `boot0` overwrites it with the detected DRAM size in MiB before
branching to stage 2. The linker script reserves `0x47000000..0x47400000` (4
MiB) for stage 2 and its working storage. The [slot format](boot-slots.md)
defines slot selection, SHA-256 verification, and the version 3 OS contract.
The OS verifies that contract's 32-byte build ID and watchdog state at EL3
before starting FreeRTOS. This microSD layout and `boot0` binary are tied to
the A733 ROM, board DRAM configuration, and SD0 wiring.

The current image-only loader has run on ports 3-1 and 3-3 under
runner-requested microSD boot. The
[boot timeline](designs/card-boot.md#the-boot-timeline-records-each-handover)
records measured reset-to-milestone times for that path. Qualifying the current
image and loader on a loss-of-RTC-power boot and proving physical fallback
while keeping the known-good slot intact remain open board work. Follow the
[approved backup and write scope](goal.md#preserve-recovery-and-storage) for every card.

## SRAM probe result

In early bring-up, the original board answered FEL identity requests with A733
SoC ID `0x1903` and protocol version 1. A Static RAM (SRAM) probe at `0x52000`
executed in AArch32 supervisor mode on Cortex-A55 r2p0 (affinity `0x81000000`)
with address translation and the data cache off and the instruction cache on.
It returned to FEL, and the saved SRAM matched on readback. Because the
instruction cache stays enabled in FEL, reloading code at a previously used
SRAM address requires explicit instruction-cache invalidation. The
[recovery gate design](designs/card-fel-recovery.md) covers the ROM entry state
and how the runner manages FEL sessions.

## DDR initialization and RAM transfer

For supervised RAM runs, the host runner uses the AArch32 wrapper in
[ddr-entry.S](../boot/a733/ddr-entry.S). The wrapper swaps out the 12 KiB of
live FEL state at `0x47000` into `0x8e000`, calls the pinned `boot0` power,
clock, and DRAM training routines (`0x48fad` and `init_DRAM` at `0x49bdd`),
writes the nine interconnect words (`0x49051`), restores CPU-L and DSU clocks
to the ROM's 494 MHz operating point, swaps FEL back, and returns. It redirects
`boot0`'s UART output to a bounded 16 KiB SRAM buffer at `0xe0000` and neither
loads TOC1 nor writes the microSD card. On the original board, training
reported 12,288 MiB of LPDDR5 and retained distinct 4 KiB test patterns at
`0x41000000` and `0x42000000`. Reported capacity and training frequencies are
qualified separately in [memory qualification](status/memory-dma.md).

The [runner](board-runner.md) owns live identity verification, DRAM
preparation, and recovery. Its loader selects a recorded restore file by the
board's Security ID (SID) eFuse when available and falls back to full training
otherwise. The [restore runbook](board-runbooks/dram-restore-records.md)
defines the record format and fallback conditions. FEL DRAM restore and the
optional [boot0 card hook](designs/dram-training-restore.md#card-training-records-have-reserved-extents)
are separate paths.

## AArch64 entry and return to FEL

An early RAM probe on the original board entered AArch64 EL3 with translation
and caches off, requested a warm reset to the ROM's forced-FEL entry at `0x20`,
and left its DRAM result intact after USB re-enumeration. The architectural
system counter advanced even though `CNTFRQ_EL0` read zero at entry. Firmware
and OS startup therefore supply the platform's fixed 24 MHz counter frequency
before FreeRTOS uses timers. The [card recovery design](designs/card-boot.md)
defines which resets pass through the first stage and how the watchdog and
recovery gate return a card boot to FEL.

## EL1 handoff and automatic reconnect access

The [physical kernel check](a733-kernel.md) covers the nonsecure EL1 handoff,
architectural timer access, and FreeRTOS startup. On supervised RAM runs, the
[bench launcher](../apps/os/bench-launch.c) executes from SRAM at `0x52000`,
verifies the host-armed 4 s watchdog (`WDT0` mode `0x41`), publishes the
version 3 contract at `0x42004000` (`boot_source = 2`) with any RAM FAT32
volume range, and warm-resets core 0 to `0x41000000` at AArch64 EL3. On card
boots, stage 2 writes the same version 3 contract structure (`boot_source = 1`),
naming the gate's 16 s watchdog (`WDT0` mode `0xb1`) and leaving the volume
fields zero so the OS mounts the card's FAT32 partition. After any reset back
to FEL, host USB device permissions apply to the newly enumerated USB node, and
the [runner](board-runner.md) admits the new instance and records the prior
boot's outcome.
