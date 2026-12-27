# Storage on the Orange Pi A733

Both Orange Pi Zero 3W boards booted from microSD on request and on
power-up. The power cycles used the current slot format on 3-1 and an
earlier format on 3-3. See
[storage status](status/storage.md) for the current cards and
[SPI storage](spi-storage-applicability.md) for external connections.
Neither board has eMMC or UFS fitted. Keep both probes off these boards.

## Native microSD access

SunstoneOS drives the microSD slot through the SD/MMC Host Controller 0
(`SMHC0`) at physical address `0x04020000`. The storage worker
([apps/os/storage.c](../apps/os/storage.c)) attempts to mount one FAT32 volume before
serving file requests through
[`sunstone_storage.h`](../include/sunstone_storage.h). On a card boot, it
mounts the microSD card's data partition. On a bench boot, it mounts a FAT32
image in DRAM while allowing an application to open the physical card
separately as a block device. One FreeRTOS SD owner task serializes all
controller operations and publishes the first open result to every waiting
task ([SD card reference](sd-card.md#2-layers-and-ownership)).

The [write fence](../include/a733_storage_fence.h) binds the card identity
to one FAT32 partition starting at sector 139,264 or later. An explicit bench
update can also open one target's header and payload range for slot A, slot B
or the monitor package. The OS always excludes sector 0 and the first stage.
Follow the [backup rules](goal.md#preserve-recovery-and-storage) and [write admission](sd-card.md#9-write-admission).

## Bounded RAM probe

The [eMMC probe](../checks/storage-probe.c) uses SMHC2 to issue identification
commands CMD0, CMD1 and CMD2. It restores the pin and clock registers and
checks their readback on exit.

## Physical evidence

The [controller experiment](hardware-worklog-20261031.md) completed CMD0,
timed out on CMD1 and returned to FEL. This establishes controller access
only. [Storage records](evidence/storage.jsonl) cover microSD operation.

## UFS initialization exposed a recovery gap

The [UFS probe](../checks/ufs-probe.c) failed to return to FEL. Keep
`SUNSTONE_EXPERIMENTAL_UFS` disabled. The revised rail, reset and register
sequence remains unverified. Any further test needs populated hardware and
a qualified failure-recovery path. See the [hardware record](hardware-worklog-20261031.md).
