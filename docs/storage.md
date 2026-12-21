# Storage on the Orange Pi A733

Both boards use microSD for native block access, FAT32 and card boot. Neither
board has populated eMMC or UFS. The [storage status](status/storage.md)
records the demonstrated modes and the remaining qualification. The
[SPI storage applicability study](spi-storage-applicability.md) covers the
unidentified external or onboard storage connections.

## Native microSD access

The OS uses the SMHC0 controller at `0x04020000`. The storage worker mounts
one FAT32 volume before serving file requests through
[`sunstone_storage.h`](../include/sunstone_storage.h). It selects the card's
data partition on a card boot and a FAT32 image in DRAM on a bench boot.
On a bench boot an application can open the card separately as a block
device. The SD owner serializes controller operations and publishes the
result of the first open to all waiters. See the
[SD card reference](sd-card.md#2-layers-and-ownership).

The runtime write fence binds the card's CID to the FAT32 partition in its
MBR and requires the partition to start at or after sector 139,264. During
an explicit bench update the fence also admits the header and payload of
one boot target. The OS fence always excludes sector zero and the first
stage. Physical writes require the backup and target approval specified in
[the goal](goal.md). See the [write admission rules](sd-card.md#9-write-admission)
and the [boot layout](designs/card-boot.md#what-is-written-where).

## Bounded RAM probe

The [diagnostic at `checks/storage-probe.c`](../checks/storage-probe.c) targets
the eMMC controller at `0x04022000` in a RAM-only image. Its command set is
CMD0, CMD1 and CMD2. The diagnostic owns its pin and clock changes and
checks restoration on normal completion. Restrict this diagnostic to
hardware with confirmed applicability.

## Physical evidence

The eMMC diagnostic completed CMD0 after resetting the controller and updating
its clock. CMD1 timed out, and the image returned to FEL after restoring its
pin and clock settings. The controller response establishes register
access. The confirmed board population determines eMMC applicability.
The [hardware worklog](hardware-worklog-20261031.md) retains the controller
experiment. The [storage evidence](evidence/storage.jsonl) covers separate
microSD identification, reads, writes and recovery.

## Reference implementation and next work

The [pinned sources](sources.md) include the board kernel CCU and pinctrl
drivers, board device trees and reference bootloader MMC drivers. The native
microSD timing and ownership are in the [SD card reference](sd-card.md).
For qualification priorities, see the [storage status](status/storage.md#open-work).

## UFS initialization exposed a recovery gap

The UFS controller probe is excluded by default through
`SUNSTONE_EXPERIMENTAL_UFS`. The hardware attempt failed to return to FEL.
The source now releases core reset before reading capability and version
registers, following the reference bootloader. That ordering, PHY startup,
local attribute reads and identification remain unproven on hardware. Any
future attempt requires a populated board and a separately qualified recovery
path. See the [hardware worklog](hardware-worklog-20261031.md).
