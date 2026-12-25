# Storage on the Orange Pi A733

Both Orange Pi Zero 3W boards use microSD for native block access, File
Allocation Table 32-bit (FAT32) storage, and autonomous card boot. Neither
board populates Embedded MultiMediaCard (eMMC) or Universal Flash Storage
(UFS). The [storage status](status/storage.md) tracks demonstrated modes and
open qualification work, and the
[SPI storage applicability study](spi-storage-applicability.md) covers
unidentified external or onboard Serial Peripheral Interface (SPI) storage
connections.

## Native microSD access

SunstoneOS drives the microSD slot through the SD/MMC Host Controller 0
(`SMHC0`) at physical address `0x04020000`. The storage worker
([apps/os/storage.c](../apps/os/storage.c)) mounts one FAT32 volume before
serving file requests through
[`sunstone_storage.h`](../include/sunstone_storage.h). On a card boot, it
mounts the microSD card's data partition. On a bench boot, it mounts a FAT32
image in DRAM while allowing an application to open the physical card
separately as a block device. One FreeRTOS SD owner task serializes all
controller operations and publishes the first open result to every waiting
task ([SD card reference](sd-card.md#2-layers-and-ownership)).

The runtime write fence ([include/a733_storage_fence.h](../include/a733_storage_fence.h))
binds the card's Card Identification (CID) to the FAT32 partition recorded in
its Master Boot Record (MBR) and requires that partition to begin at or after
sector 139,264. During an explicit bench boot-slot update, the fence
temporarily admits the header and payload of one boot slot. The OS fence always
excludes sector 0 (the MBR) and the first-stage bootloader. Physical writes
follow the backup and target-approval rules in [the goal](goal.md). See the
[write admission rules](sd-card.md#9-write-admission) and the
[boot layout](designs/card-boot.md#what-is-written-where).

## Bounded RAM probe

The standalone RAM-only diagnostic
[checks/storage-probe.c](../checks/storage-probe.c) targets the eMMC
controller (`SMHC2`) at physical address `0x04022000`. It configures the
inherited-gate checks, enables the `SMHC2` clock (`CCU+0xd20` and `0xd2c`),
muxes Port C pins (`PC0`, `PC1`, `PC5`, `PC6`, `PC8`–`PC11`, `PC13`–`PC16`),
and issues only the read-only identification commands CMD0, CMD1, and CMD2. On
normal completion or timeout, it restores every modified Port C and CCU
register and asserts exact readback before exiting. Run this diagnostic only on
hardware where eMMC population is confirmed.

## Physical evidence

On the board, the eMMC diagnostic reset `SMHC2`, updated its clock, and
completed CMD0. CMD1 timed out because no eMMC chip is populated, and the image
restored its pin and clock registers and returned to FEL. That result confirms
controller register access on `SMHC2` while leaving physical eMMC support
inapplicable on unpopulated boards. The
[hardware worklog](hardware-worklog-20261031.md) records the controller
experiment, and [storage evidence](evidence/storage.jsonl) records microSD
identification, reads, writes, and recovery.

## Reference implementation and next work

The [pinned sources](sources.md) index the vendor kernel Clock Control Unit
(CCU) and pin-controller drivers, board device trees, and reference bootloader
MMC drivers. Native microSD timing, DMA, and ownership rules live in the
[SD card reference](sd-card.md). Open qualification tasks live in
[storage status](status/storage.md#open-work).

## UFS initialization exposed a recovery gap

The standalone UFS controller probe ([checks/ufs-probe.c](../checks/ufs-probe.c),
targeting physical address `0x04520000`) is disabled by default behind the
CMake option `SUNSTONE_EXPERIMENTAL_UFS`. The initial hardware attempt failed
to return to FEL. The current source checks PMIC rails `DCDC8` (1.8 V) and
`DLDO6` (2.5 V), releases the UFS core reset (`CCU+0xd8c` bit 19) before
reading Host Controller Interface (HCI) capability (`0x00`) and version
(`0x08`) registers following the reference bootloader, queries three local
DME attributes (`0x15a9`, `0x1520`, `0x1540`) with the PHY held in reset, and
restores all modified CCU and RTC registers. That updated sequence, PHY
startup, local attribute reads, and device identification remain unproven on
hardware. Any future UFS test requires a board with populated UFS storage and a
separately qualified failure-recovery path
([hardware worklog](hardware-worklog-20261031.md)).
