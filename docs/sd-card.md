# The microSD card path

This is the developer reference for how SunstoneOS reads and writes the microSD card on the Orange Pi A733 board. It describes the code as it is. Each mechanism cites the file and function that implements it, and each measured claim cites a record in `docs/evidence/storage.jsonl` by entry identifier. Status and open items are in [the storage status](status/storage.md).

**Status.** At SDR104, 1.8 V, both ports pass exact reads at 150 MHz and 200 MHz. The scratch card on port 3-3
passes exact write and read-back at both clocks. On port 3-1 the native writer verified a partition table
at 50 MHz and 3.3 V. The OS formatted the volume at 200 MHz and 1.8 V.
The [write policy](goal.md) requires a verified backup before modifying media with data to preserve. Neither board has eMMC or UFS fitted.

## 1. Hardware

The card is served by **SMHC0**, the first of the SoC's SD/MMC host controllers (SMHC, "secure digital and multimedia card host controller", version 5.3 or later; the core refuses another version in `drivers/storage/sunxi_mmc.c:setup`). Register offsets and fields are in `include/sunxi_smhc.h`, taken from the A733 user manual, sections 11.3.8 and 11.3.9.

- **Registers.** SMHC0's registers are at `0x04020000` (`include/a733_mmc_platform.h:A733_MMC_BASE`). The command register (`0x18`) starts a command; the raw interrupt status `RINTSTS` (`0x38`) reports completion and errors; `STATUS` (`0x3c`) reports the FIFO, the data and command state machines and the level of DAT0 (the card holds DAT0 low while it is busy); `THLD` (`0x100`) sets the card read and write thresholds; `NTSR` (`0x5c`) selects the sample timing mode and phases; `DRV_DL` (`0x140`) selects the drive phases; `SAMP_DL` (`0x144`) sets the sample delay; `CSDC` (`0x54`) sets how the controller detects the card's CRC status token.
- **Pins.** `PF0` to `PF5` carry the SD clock (`PF2`), the command line and the four data lines, and `PF6` is the card-detect input (`apps/os/large_sd.c:configure`, `os_large_sd_pins`). The OS drives all six at function 2 (SDC0), pulled up, with pad drive code 1 (20 mA). The board kernel drives the command and data pins at 10 mA and the clock at 30 mA (`sun60iw2p1.dtsi`, `sdc0_pins_a` and `sdc0_pins_f`); running with those strengths changed no result, so the OS keeps 20 mA.
- **Card supply and signalling voltage.** The platform holds three PMIC rails while the card is open: `DCDC1`, `DC1SW2` and `CLDO5` (`drivers/storage/a733_mmc_platform.c:metadata`, stages `RAIL` and `SUPPLIES`). The card's 3.3 V supply is not switched while the OS runs; no code removes card power, and a card keeps its 1.8 V signalling state until board power is removed. The signalling level of the pin bank (the PF bank) is a selector at `0x02000070` bit 0 (0 selects 1.8 V, 1 selects 3.3 V) and a status at `0x02000048` bits 11:10 (value 3: the bank reports 1.8 V); `a733_mmc_platform.c:core_sd_signal` writes and polls them.
- **Clocks.** The module clock register is at `0x02002d00` and the bus gate and reset at `0x02002d0c` (`A733_MMC_MODULE`, `A733_MMC_BUS`). The module clock selects its source in bits 26:24 and a divider in 4:0. Identification uses the 24 MHz oscillator divided by 30, which gives a 400 kHz card clock because the card clock is half the module clock (`include/sunxi_mmc.h:SUNXI_MMC_MODULE_IDENT`). Data transfers use `PERI0_400M` divided by 4 to 32, by 2 for 100 MHz, or by 1 for 200 MHz. The 150 MHz point uses `PERI0_300M` divided by 1. `PERI0_300M` is `PERI0_2X` divided by 4; the platform proves that clock stable and its gates open before it admits 150 MHz (`a733_mmc_platform.c:peri300`).
- **Interrupt.** SMHC0 is GIC SPI 161, INTID 193 (161 + 32), level high (`apps/os/large_sd.c:os_sd_irq`). The platform requires the line masked at open (`a733_mmc_platform.c:masked`) and again whenever the controller is not running a command in interrupt mode (`gic_ok`); the owner unmasks it only after interrupt completion is switched on (section 2).
- **Internal DMA (IDMAC).** The controller moves data between its FIFO and memory by itself, following a chain of 16-byte descriptors in memory: four 32-bit words `config`, `size`, `buffer` and `next` (`include/sunxi_mmc.h:sunxi_mmc_dma_descriptor`). `buffer` and `next` hold physical addresses shifted right by two. `config` carries: `OWN` (bit 31, set by software, cleared by the IDMAC when it has used the descriptor), `CH` (bit 4, chained), `FD` (bit 3, first), `LD` (bit 2, last) and `DIC` (bit 1, no interrupt on completion). Each descriptor covers up to 4 KiB (`SUNXI_DES_SIZE_SDMMC_V5P3X`, board kernel `sunxi-mmc-v5p3x.c:55`). Reads and legacy write declarations use one slot per 4 KiB of data, rounded up. The OS write owner uses one slot per sector to observe transfer progress. Each chain ends with a zero descriptor. The driver derives the maximum transfer from the descriptor span registered by the owner. PIO and DMA both fit the controller's 32-bit byte count (A733 User Manual §11.3.8.6) and the card's arguments and remaining sectors. SD CMD23 has a [32-bit block count](https://www.sdcard.org/wp-content/themes/sdcard-org/dl.php?f=Part1PhysicalLayerSimplifiedSpecificationVer9.10Fin_20231201.pdf) (§4.15) and does not lower the controller's limit of 8,388,607 whole 512-byte sectors. This driver terminates multiblock commands with CMD12. `sunxi_mmc.c:dma_start` builds the chain and `DLBA` (`0x84`) points at it. The descriptors live in uncached memory; the data buffers are cached, so the owner cleans or invalidates them around each transfer (section 5). `FTRGL` (`0x40`) is `0x200700f8` (8-word bursts, receive watermark 7, transmit watermark 248), the board kernel's value for SDC0 (`sunxi-mmc.c:3630`).

### The PF bank's withstand mode across the boot chain

`GPIO_POW_MOD_SEL` at `0x02000040` sets, per pin group, the mode of the internal withstand circuit; the PF field is bits 11:10 (A733 User Manual V1.00, section 18.14.6.2): `00` and `10` fix it at 3.3 V, `01` makes it follow the voltage the SoC detects on the group (adaptive), and `11` fixes it at 1.8 V. The whole register's reset value is `0x01155550`, which puts PF in adaptive mode. `GPIO_POW_VAL` at `0x02000048` bits 11:10 report the detected PF voltage (`10` 3.3 V, `11` 1.8 V), and `0x02000070` bit 0 selects the PF supply level (1 3.3 V, 0 1.8 V).

| Step | Vendor chain | SunstoneOS |
| --- | --- | --- |
| Boot ROM, card boot | Not recovered: the ROM reaches the PIO block through a computed base, which the literal scan of [brom-mmio.json](vendor-firmware/data/brom-mmio.json) cannot see. | The same ROM runs. |
| boot0 board setup | Writes `0x01155550` to `0x02000040` when its condition routine `0x5d9f0` returns 1 (board setup `0x48fac`, literal pool `0x4902c`), which returns PF to adaptive. | Does not run on the warm path through the card gate. |
| Kernel pin control | On the A733 (`SUNXI_PCTL_HW_TYPE_4`, mode select `0x40`, status `0x48`, PF switch `0x70`) the board kernel's `pinctrl-sun60iw2.c` sets `auto_power_source_switch`, and in that "auto hard" withstand mode `pinctrl-sunxi.c` skips every write to the mode register; it assumes the boot chain left PF adaptive. | On a board whose description declares the PF supply switchable (`a733_mmc_platform_config.pf_switchable`; set in `large_sd.c:configure`), `a733_mmc_platform.c:voltage` at the open's baseline moves a fixed 3.3 V field (`00` or `10`, with the bank reporting 3.3 V and the selector at 3.3 V) to `01`, reads it back, and records the field found (`pf_found`). Stage `CLOSE_WAIT` writes the field found back after the bank is at 3.3 V again. A board that declares PF fixed keeps the field as found and runs at 3.3 V. |
| Kernel PF 1.8 V switch | `sunxi_power_auto_switch_pf`: writes `0x70` to 0 once, polls `0x48` bit 10 every 100 µs for up to 10 ms, waits 10 µs, and stops the kernel if the bank does not report the new level. | `a733_mmc_platform.c:ENTER_1V8` (reopen) and `core_sd_signal` (first switch): write `0x70` bit 0 to 0 once with the card clock stopped, poll `0x48` bits 11:10 for value 3 within 10 ms, then keep the clock stopped 10 ms. Both require the PF mode at the baseline to be `01` (as found, or as set on a switchable board); on a board declared fixed with any other mode, the first open stays at 3.3 V and a reopen of a card still at 1.8 V fails in `ENTER_1V8` with nothing written. |
| Supply | The PF supply is the board's 1.8 V/3.3 V switchable rail; the kernel only reads it. | The platform holds `CLDO5` and requires it programmed at 1.8 V before `ENTER_1V8`. |

On port 3-3 after the first-stage install, the open found the PF field at `00` (fixed 3.3 V), the status at `10` (3.3 V) and the selector at 1, at both the first open and the reopen (run `1794594657134903775-717742af`, record value `0x83184c0d`). On 11-12, before the install, the same reopen passed, which requires `01`.

The native register filter admits a write of `0x02000040` only from the open's owner task, in the UHS-I profile, on a board declared switchable, with only bits 11:10 changed: from `00` or `10` to `01`, then from `01` back to the value it replaced (`a733_mmc_platform_native.c:pf_mode`). A watchdog reset during a run leaves the field at `01`, the register's reset value. `checks/a733-mmc-uhs.c` opens a switchable board from `00` and from `10`, first open and reopen, and requires SDR104 with the field restored after close; a board declared fixed keeps 3.3 V high speed. `checks/sd-return-close.c` (lifetime variant 6) runs the same lifetime through the native filter with a reset at every poll.

## 2. Layers and ownership

Each layer owns one thing and calls only the layer below it.

| Layer | Source | Owns | Calls |
| --- | --- | --- | --- |
| SDK file API | `include/sunstone_fs.h`, `drivers/storage/sunstone_fs.c` | file descriptors, per-file RAM buffers | the FAT32 service |
| FAT32 service | `include/fat32_rw.h`, `drivers/storage/fat32_rw.c` | the volume layout, the write order, recovery at mount | a block device (`struct fwr_device`: read, write, sector count, allocation unit) |
| OS owner | `apps/os/sd_owner.c`, `apps/os/large_sd.c` | the one task that touches the controller; the open, the mode record, the retry loops | the platform |
| Platform | `drivers/storage/a733_mmc_platform.c`, `a733_mmc_platform_native.c` | clock, pin and rail leases; the pin-bank voltage; the GIC line; the register filter; deadlines | the core |
| Core | `drivers/storage/sunxi_mmc.c` | the command and protocol state machine, the controller registers through callbacks | register callbacks supplied by the platform |

- **Core.** `sunxi_mmc.c:sunxi_mmc_poll` advances a state machine (`sunxi_mmc.c:command_step` for one command, `protocol` for the sequence) by bounded steps, and never blocks. It has no hardware ownership: every register access goes through `struct sunxi_mmc_ops`, which the platform supplies. It reports a state (`SUNXI_MMC_IDENTIFY`, `READY`, `READING`, `WRITING`, `DONE`, `FAULT`) and a wait hint (`sunxi_mmc_wait_hint`: none, an interrupt, or a timer) so that the caller can sleep instead of polling.
- **Platform.** `a733_mmc_platform.c` leases the clocks, pins and rails from the OS providers, checks through an open and a restart that the clock, rails, pin bank and GIC line are in the state the core assumes (`running`), and before each transfer that it still holds its leases and that the card is present, and gives every operation an absolute deadline. A violated check retains the platform: it keeps its leases and refuses all further operations (`fail_at`). Register accesses pass through `a733_mmc_platform_native.c:a733_mmc_platform_native_address_selected`, which admits only the SMHC0 registers the core uses and CMD25 and the write threshold only after a verified bounds object is bound (`a733_mmc_platform_native_bind_bounds`). Every OS image links this write path; the card's write fence decides where it may write (section 9). A read-only build (`SUNXI_MMC_READ_ONLY`, the raw probes) contains no write command; `checks/sd-read-only.py` verifies that in the linked image.
- **OS owner.** One FreeRTOS task, the owner, performs every card operation, because the register filter admits only the task that opened the card (`sd_owner.c:owner_main`). It serves one mailbox of one request: the storage service's reads and write pieces. The owner derives the size of a write piece from the registered descriptor span. Callers sleep on a task notification until the owner finishes. `large_sd.c:os_sd_open_owner_device` configures and opens the platform; `os_sd_open_owner` then registers the interrupt and arms it; `os_sd_close_owner` restores the clock, pins and rails.
- **Owner start and open.** In every OS image the OS start list creates the owner (`sd_owner.c:os_sd_start`, the `sd` entry of `apps/os/os-services.h`), and the owner sleeps on its request notification with the card unpowered. On a card boot the storage service is the card's only user (`apps/os/sd-file-region.h`): its startup pass on a card boot asks the owner to open the card (`os_sd_card_open`, `sd_owner.c:start`); every call made before the open has finished waits for the open's one result. The owner stores the result and then sets one event-group bit, which it never clears (`publish_ready`); the bit wakes every waiting caller, a later call returns at once, and a task notification cannot end the wait (`wait_ready`). The owner registers its own deadline slot when it opens the card, and every wait of the open has a deadline (`large_sd.c`). A caller waits up to the open bound in `apps/os/sd_hw.h` (`OS_SD_OPEN_BOUND_US`). That bound is the sum of the PMIC wait, the interrupt mask, two identifications, the reopen's one-sector read with its recoveries, the close before the reopen, and the interrupt re-arm. An open that has not finished by then answers 0.
- **The main task's waits and the watchdog.** The OS supervisor (`apps/os/services.c`) stops renewing the watchdog when the application makes no progress report for its progress window (1 s unless the application's init hook calls `ss_progress_window`). The main task usually makes the storage calls and reports progress, so its waits for the open and for each request are its OS wait (`application.c:os_application_wait_unless`), which declares it blocked (`board_service_blocked_until`) up to the wait's limit plus the window. For the open the limit is `OS_SD_OPEN_BOUND_US`; for a request it is the bound of the request's kind (`sd_owner.c:request_bound_us`). The owner holds a request on its caller's stack until it finishes, so past that limit the main task waits on, and the watchdog's renewal stops one window later: a request that hangs is caught one window after its bound. Other tasks wait for the open with the same bound and for a request without one; they report no progress of their own.
- **Request bounds.** The read attempt uses the 100 ms card access
  allowance plus the wire time at the selected clock and bus width. A
  DMA write reserves up to 500 ms per block along with a separate 500 ms
  allowance after the automatic CMD12. Once the OS stops, the whole
  operation also ends at the stop's bound (`large_sd.c:sd_deadline`,
  `os_stop_deadline_us`). [SD Physical
  Layer Simplified Specification 9.10 §§4.6.2.1 and 4.6.2.2](https://www.sdcard.org/wp-content/themes/sdcard-org/dl.php?f=Part1PhysicalLayerSimplifiedSpecificationVer9.10Fin_20231201.pdf)

  The owner bounds identification and recovery from the ACMD41 interval,
  controller waits and the finite tuning sequence. The card must finish
  ACMD41 within one second of its first operational ACMD41. Each recovery
  further includes the interrupt mask and re-arm. The ladder permits up
  to seven restarts and eight attempts, and a successful request resets
  the same-mode retry. [SD Physical Layer Simplified Specification
  9.10 §4.2.3](https://www.sdcard.org/wp-content/themes/sdcard-org/dl.php?f=Part1PhysicalLayerSimplifiedSpecificationVer9.10Fin_20231201.pdf)

  `apps/os/sd_hw.h` calculates a watchdog wait for each request kind.
  File reads use the configured sector limit and the slowest admitted
  clock during 3.3 V fallback. The deadline for each attempt covers
  submission, completion and collection of the result. The fence budget
  includes the read of sector 0. A write run includes the command boundaries and allocation
  units it can cross.

  The default storage-write test plans 803 ms per 4 MiB flush using the
  p99 measured on port 3-1 (section 11). It adds identification, an
  allowance for recovery and the application supervision window, about
  124 s in the worst case, which the board runner's default limit (180 s)
  covers. The driver bounds each operation by its own timeout and, once the OS stops,
  by the stop's bound, so the test can still sync and close.
- **Interrupt completion.** `large_sd.c:os_sd_irq` reads the masked status `MINTSTS`, accumulates it for the core (`irq_taken`), writes the same bits back to `RINTSTS` to acknowledge them, and wakes the owner. `storage_wait.c:storage_wait_run` polls, then sleeps on the interrupt or a one-shot timer as the core's wait hint says; a recheck timer bounds each interrupt sleep, so a lost interrupt delays a request and never hangs it.
- **The storage service.** Every OS image has the storage service, a core service (`apps/os/storage.c`, the `storage` entry of `apps/os/os-services.h`): on a card boot it mounts the card's FAT32 data partition, and on a bench boot the FAT32 image that the runner placed in DRAM, through a RAM block device under the same FAT32 code. The service's worker task mounts the volume when the OS starts, whatever the radio, SSH or the network are doing, and holds the volume and every descriptor; see "The storage service" below.
- **Records.** `ss_storage_diagnostic` and `ss_storage_mode` (`include/sunstone_storage.h`) return the failure and mode records of section 8.

### The storage service

`apps/os/storage.c` is the one FAT32 writer of an image that links it. SSH, the shell's settings commands, the radio's Wi-Fi networks and the application use the volume through its queue; none of them mounts, unmounts or closes it.

- **Space for new files.** `ss_storage_space` reports the mounted volume's data capacity and FAT32 cluster size. The worker estimates available bytes from the cached free count and open writers' buffered data and reservations without reading the card. The FSInfo count can be stale. Check `available_known` before using the estimate and handle a full volume during writes. A read-only volume has zero available bytes.
- **Startup pass.** The worker's first work, before it serves any request:
  1. On a bench boot it takes the volume in DRAM that the contract names (`os_boot`, `os_volume_memory`), which is writable.
  2. On a card boot it asks the SD0 owner to open the card (`os_sd_card_open`). The owner binds the card's write fence (section 9); the volume is writable when the fence is bound (`os_sd_file_writable`) and read-only otherwise.
  3. It probes and mounts the volume. A dirty volume is recovered here, once, by this owner: no other writer exists in the image.
  4. It reads the board name (`/sunstone/name`) for SSH, and, when the radio is waiting for card networks, every 260-byte file of `/sunstone/wifi`. Each Wi-Fi record is read into the worker's stack, handed to the radio's list (`wifi_card.c:os_wifi_card_load`), and wiped, with the volume's cluster buffer. The owner's read bounce buffer is then overwritten with the volume's boot sector. The pass always ends with `os_wifi_card_loaded`, mounted or not, so the radio never waits longer than the pass.
  5. It publishes the outcome: 2 writable, 1 read-only, or the failed step (`ss_storage_mounted`).
- **Clients.** The application calls `ss_storage_mounted` and `ss_file_open`, `ss_file_read`, `ss_file_write`, `ss_file_sync`, `ss_file_close`, `ss_file_stat`, `ss_file_mkdir`, `ss_file_remove`, `ss_file_rmdir`, `ss_file_rename`, and the listing `ss_dir_open`, `ss_dir_read`, `ss_dir_close` (`include/sunstone_storage.h`). SSH uses the same worker through its asynchronous queue and its blocking file system (`apps/os/storage.h`), and runs the card identity and login keys on the worker (`os_storage_exclusive`). The radio's bring-up reads its files in one request that the worker serves with its own code (`os_storage_read_files`). Every call first waits for the startup pass.
- **Flush buffers.** Every open is served at once; nothing is declared first. A reader needs only its descriptor. A writer's flush buffer comes from the heap, starts at 4 KiB and doubles as the file buffers more, so that the buffered bytes stay below half of it (`grow` in `sunstone_fs.c`: below half, `fwr_service` starts no flush, so a file that fits is written once, at its sync or close). The most it takes is `SS_FILE_WRITE_BUFFER_BYTES` (16 MiB: the 4 MiB unit the card is programming and 12 MiB behind it), which a file reaches once it buffers more than 4 MiB. The buffer returns when the file closes. A stop's flush bound counts the buffers' actual sizes (`retire_bound`). The SD owner copies each flush into its own DMA buffer before the write (`large_sd.c:hw_write_piece`), as it does for every FAT write; only `ss_card_open` registers a write region of its own.
- **Clean at idle.** When the worker's queue drains, the volume's dirty flag is set and no file is open for writing, the worker marks the volume clean (`fwr_checkpoint` in `storage.c:checkpoint_drained`): FSInfo when its counts changed, then the clean flag in both FATs, 3 sector writes at most. A volume left dirty by a failed operation stays dirty. The board is often switched off by removing power, and a watchdog reset or a crash also ends a session without unmounting; a commanded stop or reboot unmounts the volume itself. Without this step, a session that wrote anything leaves the volume dirty, and the next mount recovers it. Recovery reads both FATs in full: 15 MB for the 31 GB volume of port 3-3 and 30 MB for the 62 GB volume of port 3-1, estimated from read speed at 0.22 to 0.45 s and 0.35 to 0.5 s, against about 5 ms for a clean mount. It then writes the same 3 sectors. The cost is in sector writes. A settings save (`os_storage_file_replace`) wrote 9 sectors before, plus 5 per session: 2 for the dirty flag and 3 at the next boot's recovery. It now writes 14, so each save after a session's first costs 5 more. A drain with the flag clear reads and writes nothing. Two calls in a row, such as a close and then a rename, are two bursts when the queue drains between them: mimus's settings save does this and costs 19 sectors instead of 9. Opening the file itself with the truncate flag (`SS_FILE_TRUNCATE`, which `sunstone_fs.c:ss_open` maps to `FWR_O_REPLACE`) replaces it in one burst: the close makes the new data and chain durable and then switches the directory entry in one sector write. `checks/storage-service.c:clean_at_drain` checks the clean flag's changes and the idle drain.
- **Retirement.** The volume serves for as long as the OS runs: SSH and the shell use it after an application has finished. Only the OS stop retires the service (`storage_quiesce_step`, class QUEUES): admission closes, the accepted requests drain, every descriptor still open closes, and the volume is unmounted with its clean flag set. The stop's DEVICES class then closes SD0.
- **Board results** (port 3-1, 2026-12-13, [evidence](evidence/storage.jsonl)). `apps/storage-check` keeps a one-byte boot count on the volume through the service, in an image with no radio, network or SSH; its verdict is the result's first word, which survives the reset that ends a card boot.
  - Two FEL runs read 0 and wrote 1, then read 1 and wrote 2 (`1797185130068442806-8953b9bc`, `1797185185483863202-3170fd58`).
  - Two boot-once card boots from slot B generation 10 read 2 and wrote 3, then read 3 and wrote 4. Both ended at the stop-on-finish record (GP2 `0x0c0240b1`, LAST `0x01115000`, FAULT 0), 28.4 s after the reset request (`1797185616036072184-6ee4023e`, `1797185663988924307-a897de27`).
  - Two networked bench SSH runs used the same mount. In the first, SFTP uploaded a 131,072-byte file and downloaded the count that the card boots had written, and the shell listed both files. After a reset, the second run downloaded the upload unchanged. Both returned with the shell's `storage` 2 and the service stopped (`1797185865806898023-19a42a09`, `1797185935167439789-01d9975f`).

An eMMC card uses the same core with `SUNXI_MMC_EMMC` (CMD1 identification, `P_MMC_QUERY` and `P_MMC_OCR` in `sunxi_mmc.c:protocol`); no eMMC is fitted, so that path is exercised only on the host.

## 3. Identification

`sunxi_mmc.c:setup` runs once, before any command: it checks the controller version, soft-resets the controller, clears the interrupt masks, writes the timing registers (`NTSR` to the old mode with zero phases, `CSDC` to 3, `DRV_DL` command 180 and data 90 degrees, `SAMP_DL` to `0x80`, `TMOUT` to its maximum), and starts the 400 kHz clock with `DAT0` masked during every clock update. A clock update commands the controller to latch a new clock; while a card holds DAT0 low (busy), an update without the mask waits for it, so every update in the core sets the mask, as the board kernel's `sunxi_mmc_oclk_onoff` does.

`sunxi_mmc.c:protocol` then sends, in order:

1. **CMD0** (go idle) with the initialization clocks, then **CMD8** (interface condition, pattern `0x1aa`). A different pattern is `SUNXI_MMC_UNSUPPORTED`.
2. **CMD55 and ACMD41** (operating condition), repeated about once a millisecond until the card reports ready, within the deadline. ACMD41's argument requests high capacity and, in the UHS-I profile, the 1.8 V switch (S18R) when the platform offers it (`core_sd_signal`, `SUNXI_MMC_SIGNAL_QUERY`).
3. **CMD11** (switch to 1.8 V), only when the card answered ready with S18A (accepts 1.8 V) set. See below.
4. **CMD2** (CID, the card's 128-bit identity), **CMD3** (relative card address), **CMD9** (CSD, the card's capacity and capabilities), **CMD7** (select), **CMD13** (status, until the card is in the transfer state). `sunxi_mmc.c:sunxi_mmc_capacity` decodes the capacity from the CSD.
5. **CMD55 and ACMD51** (SCR, the card's supported features) and **CMD55 and ACMD6** (four-bit bus). The SCR must report a supported specification version and four-bit support, or the card is `SUNXI_MMC_UNSUPPORTED`.
6. **CMD6** (switch function), checking and then setting group 1. At 3.3 V the function is high speed (function 1). At 1.8 V the core selects SDR104 (function 3) when the card supports it, the ceiling allows it, and the card is not busy with it, else SDR50 (function 2), else SDR25 (`protocol`, cases `P_SD_UHS_CHECK` and `P_SD_UHS_SET`).
7. **The clock change** (`sunxi_mmc.c:sd_clock`): stop the card clock with DAT0 masked, set the module divider, write the timing registers of the chosen mode (section 4), restart the clock.
8. **Tuning** at SDR50 and SDR104, then **CMD13** to confirm the card is ready, which ends identification (`P_SD_MODE_STATUS`).

**The 1.8 V switch (CMD11).** A UHS-I card accepts CMD11 only after it has answered ACMD41 with S18A set. The core follows the Linux and board kernel sequence in `sunxi_mmc.c:sd_signal`: check that the card holds DAT3 low, send CMD11, stop the clock with the voltage-switch update, let the platform move the pin bank to 1.8 V and wait up to 10 ms for the bank to report it, keep the clock stopped 10 ms, restart it, then require DAT3 high and the controller's voltage-switch-done and command-done bits within 10 ms (the vendor's 1 ms plus 10 ms). A failure after the card accepted CMD11 is `SUNXI_MMC_SIGNAL`: the card is left in an undefined voltage state, and only removing board power restores it.

**A card already at 1.8 V.** A card keeps 1.8 V signalling until power is removed, so after a watchdog reset the card may still be at 1.8 V. At 3.3 V such a card answers CMD8 and ACMD41 normally but with S18A clear, and its CMD6 group 1 support field (status byte 13) reports SDR50 or SDR104, which a card without UHS-I never reports. `include/sunxi_mmc.h:sunxi_mmc_card_found_at_1v8` encodes that rule. The owner then reads one sector so that the platform may close, closes it with the bank at 3.3 V, and opens again with the bank moved to 1.8 V first and the core told to re-enter (`large_sd.c:os_sd_open_owner_device`, the `start18` loop; `sunxi_mmc.c:sunxi_mmc_reenter`). In re-entry the core sends CMD0, CMD8 and ACMD41 with S18R, accepts the answer with S18A clear, and skips CMD11 (`protocol`, case `P_SD_OCR`, flag `reenter`). CMD0 does not change a card's signalling level (SD Physical Layer specification 4.2.1).

**Tuning (CMD19).** In SDR50 and SDR104 the host tunes the sample point of the card's output at the selected clock. The controller can delay its sampling by 0 to 63 steps (`SAMP_DL` bits 5:0, bit 7 enables the software delay). The board kernel's `sunxi_mmc_execute_tuning` (`sunxi-mmc.c:2432-2640`) sends CMD19 twenty times at each delay (`MMC_TUNING_RETRY_TIMES`; `sunxi-mmc.h:611`) and compares each 64-byte block with the fixed tuning pattern; a delay passes when all twenty match. After delay 63 it takes the first longest run of passing delays and chooses its midpoint, `start + width / 2` (`sunxi-mmc.c:get_best_sdly`, line 2406). A run shorter than 12 delays (`TUNE_WINDOW`; `sunxi-mmc.c:2448`) is no window. Neither the kernel nor the specification gives a reason for twenty; it guards against a delay at the edge of the eye that matches one block by chance, which matters only for the delays the choice rests on. `sunxi_mmc.c:tune_advance` therefore sends one CMD19 at each delay, applies the same rule to that map, and then sends twenty at each of the 12 delays whose midpoint is the chosen delay (the run the threshold asks for). When all 240 match, the chosen delay meets the kernel's rule on the kernel's evidence, after 304 commands instead of twenty at every passing delay (710 for a window of 34). When any fails, the kernel's sweep runs in full and its result stands, so the open costs at most 304 commands more than the kernel's sweep. A single-pass map with no run of 12 is final: a delay matches twenty blocks no more often than one. The single pass finds the window's edges with one block each, so its midpoint can differ from the full sweep's by about half the number of marginal edge delays; `checks/sunxi-mmc-uhs.c` covers both a marginal delay inside the confirmed run (the full sweep runs) and one at an edge. At 200 MHz the host keeps SDR104 selected at 1.8 V and sweeps again at 150 MHz. If the sweep at 150 MHz also finds no window, the mode steps down to SDR50 when the card has it and to SDR25 otherwise. A command aborted by a failed attempt is recovered as the vendor does: reset the controller at once, restore the registers, update the clock with DAT0 masked (`sunxi_mmc.c:tune_recover`). On card 3-3 the SDR104 window is 18 to 63 and the chosen delay 41 (entry `1793692075400545011-09988217`); at SDR50 every delay passes and the chosen delay is 32.

**Waiting in the open.** The controller's interrupt is armed only once the card is ready (`large_sd.c:os_sd_open_owner`), so the owner polls identification and tuning. Once the core runs, the owner follows the core's wait hint (`large_sd.c:os_sd_open_owner_device`). With no wait named, a command is on the bus, and the owner polls again at once after yielding to any ready owner of its priority on core 0. With a timer named (CMD0's 1 ms hold, the ACMD41 interval, a busy card, a tuning recovery's 100 µs), it sleeps until the timer ends. Before the core runs, and while the platform answers `BUSY`, it polls for up to 1 ms and then pauses 1 ms, so that the PMIC task can answer. A CMD19 spends about 1.5 µs on the bus at 200 MHz (a 48-bit command and response, and a tuning block of 146 clocks per line); the rest of each command is the card's access time, which the specification bounds at 40 CMD19 in 150 ms (section 4.2.4.5) and which was about 250 µs for a read at high speed (entry `sd-dma-lifetime-a`), and the platform's check of about 25 to 30 clock, GIC and pin registers on each poll of the open (`a733_mmc_platform.c:controller`). With a 1 ms sleep after every 1 ms of polling and twenty CMD19 at each delay, 3-3 took 0.60 s from the 1.8 V reopen to the ready card: about 0.75 ms per CMD19 if the 200 MHz sweep found a window as wide as the 34 delays of entry `1796969303767411811-16098c46` (about 710 CMD19). The boot log's `card tuning started` and `card identified` lines measure the sweep.

## 4. Modes

The OS owner opens the card in the UHS-I profile (`SUNXI_MMC_SD_UHS_SDR104`), which selects the fastest mode the card, the platform and the current ceiling allow. `card.timing` numbers the modes: 3 SDR104, 2 SDR50, 1 SDR25 or high speed, 0 SDR12 or default speed. The boot-time readers use older profiles (default speed or high speed at 3.3 V) with fixed registers.

The OS uses a 400 MHz module clock for 200 MHz SDR104 on SMHC0. Set `SUNSTONE_A733_OS_SD_SDR104_200=OFF` to start SDR104 at 150 MHz. The A733 datasheet V0.93 section 3.2.3 and Table 5-16 specify 200 MHz at 1.8 V. User Manual V1.00 section 4.1.6.128 assigns CCU mux value 1 to PERI0_400M. The host admits that parent with both factors set to one while the card clock is stopped and PF signals at 1.8 V. It checks that the qualified 150 MHz parent exists before trying 200 MHz. A rejected 200 MHz timing stays rejected through recovery in the same open.

The vendor sources are the board kernel at the commit pinned in `checks/sunxi-mmc-uhs.py`: `sunxi-mmc.c`, `sunxi-mmc.h` and `sunxi-mmc-v5p3x.c` under `bsp/drivers/mmc/`, and `sunxi-mmc-v4p5x.c` (the file that holds the `v4p6x` method) under `mmc-sdc3/`. The board kernel starts SDC0 in the first method; its in-kernel tuning then switches the host to the second and never switches back, so a tuned mode runs with the second method's rules. `checks/sunxi-mmc-uhs.py` parses the pinned sources and `checks/sunxi-mmc-uhs.c` compares every mode's registers with them.

| Mode | Voltage | Module clock, card clock | Timing registers, reads | Timing registers, writes | Vendor source |
| --- | --- | --- | --- | --- | --- |
| identification | 3.3 V or 1.8 V | 24 MHz / 30 = 800 kHz, 400 kHz | `NTSR` old mode (bit 31 clear), phases 0; `DRV_DL` command 180, data 90; `SAMP_DL` `0x80` (delay 0); `CSDC` 3 | same | `sunxi-mmc-v5p3x.c:820-828` (400 kHz row), `:610-630` (`CSDC`) |
| DS (default speed) | 3.3 V | 400 MHz / 8 = 50 MHz, 25 MHz | `NTSR` bit 31 set, phases 0; `DRV_DL` command 180, data 90; `SAMP_DL` `0x80`; read threshold off | the same; write threshold per CMD25 | `sunxi-mmc-v5p3x.c:829-837` (26 MHz row) |
| HS (high speed) | 3.3 V | 400 MHz / 4 = 100 MHz, 50 MHz | `NTSR` `0x80000110` (bit 31 set, data and command phase 1); `DRV_DL` command and data 180; `SAMP_DL` `0x80`; read threshold off | the same | `sunxi-mmc-v5p3x.c:838-846` (52 MHz row) |
| SDR12 | 1.8 V | as DS | as DS | as DS | as DS |
| SDR25 | 1.8 V | as HS | as HS | as HS | as HS |
| SDR50 | 1.8 V | 400 MHz / 2 = 200 MHz, 100 MHz | `NTSR` old mode, phases 0; `DRV_DL` command and data 180; `SAMP_DL` `0x80` and the tuned delay; read threshold 512 bytes on | see below | `sunxi-mmc-v4p5x.c:302-306` (data drive 180), `:810-814` (old mode), `:425-429` (delay), `:854-908` (threshold) |
| SDR104 | 1.8 V | 300 MHz / 1 = 300 MHz, 150 MHz | as SDR50 | see below | as SDR50 |
| SDR104 | 1.8 V | 400 MHz / 1 = 400 MHz, 200 MHz | as SDR50 | see below | A733 datasheet Table 5-16 |

- **Registers common to every mode.** `CSDC` is 3 (the CRC-status detect parameter for every mode but HS400, `sunxi-mmc-v5p3x.c:610-630`, `sunxi-mmc-v4p5x.c:820-833`); `EDSD` bit 31 is clear; `FTRGL` is `0x200700f8`; the bus width register is 4-bit; `TMOUT` is the maximum outside tuning; the automatic CMD12 argument register `A12A` is 0.
- **Thresholds.** For a read in a tuned mode the core sets the card read threshold to the block size with the enable bit (`THLD` = `block << 16 | 1`, write threshold bit clear), as the vendor's `thld_ctl` does for SDR50 and SDR104 reads (`sunxi_mmc.c:command_step`, `sunxi-mmc-v4p5x.c:854-908`). For a CMD25 it sets `THLD` = `512 << 16 | 4` (write threshold enable, read threshold off); the vendor does the same for every 512-byte write (`sunxi-mmc-v5p3x.c:647-701`).
- **Tuned writes run in the new timing mode.** The old timing mode with the read sweep's delay does not see the card's CRC status token at 100 and 150 MHz (section 6). Every write that completes on a board, SDR25 at 1.8 V and high speed at 3.3 V, runs in the new mode. At the CMD25 of a tuned card the core therefore writes `NTSR` bit 31 set with data and command sample phase `SUNXI_MMC_WRITE_NTSR_PHASE` (0, the board kernel's row for 104 and 208 MHz, `sunxi-mmc-v5p3x.c:865-882`) and `SAMP_DL` `0x80` (delay 0), and when the data and the automatic stop are done it writes the old mode and `0x80 | tuned delay` back (`sunxi_mmc.c:command_step`, `protocol` case `P_WRITE_DMA`). This write mode is not copied from the vendor: the vendor writes in the old mode and, on a write error, retries the request with `SAMP_DL` set to 0 and then raised by 2 per retry (`sunxi-mmc-v4p5x.c:1026-1095`).
- **Mode changes.** A clock change is: stop the clock, set the divider through the platform, write the registers, restart (`sunxi_mmc.c:sd_clock`); `uhs_registers` writes the tuned-mode set and reads it back to verify.

## 5. Read protocol

The OS splits contiguous FAT32 reads into commands of at most 2,040
sectors by default. For a 4 MiB command, pass
`-DCMAKE_C_FLAGS=-DOS_SD_READ_SECTORS=8192` to `tools/configure.py` in a
separate build directory. The setting accepts 1 to 8,192 sectors of 512 bytes.
The shared buffer holds at least 2,040 sectors for writes. It grows to
the read limit when that limit is higher. Stage 2 uses its own 128 KiB
buffer.

The default keeps requests short and saves 3 MiB plus 4 KiB of staging
memory. On one 8 MiB extent on port 3-1, the 4 MiB limit improved raw
throughput by 2.50% at 200 MHz. The longest observed request rose from
11.936 ms to 46.039 ms. Both limits used the same 4 MiB buffer for the
comparison. The timings cover two passes per limit on one card.
[Storage record `1797953275068285711-d82e101f`](evidence/storage.jsonl)

The [host controller model](../checks/sunxi-mmc-write-dma.c) checks data
and cache handoff through 4 MiB. The [owner model](../checks/os-quiesce-storage-wait.c)
reads the same 8,193-sector contiguous file in five requests at the default
limit and two at the maximum.

For a read-only comparison, build `large-region-test` with the 4 MiB limit
above. Use the [backup probe](../apps/sd-backup-probe/README.md) to capture
one contiguous range of 16,384 sectors with varied data. Decode with the
same `--ranges FIRST:16384` used for capture. The report omits the sector
addresses, so use the range from the frozen input. Save the JSON summary
and binary backup from that decode together.

Pass the parsed summary and backup bytes to
[`sd_reference(summary, backup)`](../apps/large-region-test/host.py).
It checks the backup digest, continuity and card bounds. Save the returned
bytes as the bench input and launch with `--input sd-read=PATH` without
write approval.

[The diagnostic](../apps/large-region-test/sd-read.c) calls
[`ss_card_open_read_only`](../include/sunstone_storage.h). The call rejects
write approval or an insufficient command limit before opening the card.
The SD owner reads sector zero once outside the timed interval so the platform can
close even if the card ID or capacity differs. On a match the diagnostic
reads the captured range. It opens no write fence.
Each pair of passes compares the two command sizes, reversing the order
for the second pair. The 2,040-sector
passes end with a 64-sector command. Times include the owner wait and the
copy into application memory. The controller deadline covers only the
device operation. After each pass the application compares every byte
with the bench input outside the timed interval. Use
`failures(decode(payload), reference)` with those same bench input bytes
to check the card, range, clock, interrupts and recovery status.

A stop during recovery closes admission to further reads. If the stop arrives
while the owner re-identifies the card, the owner retires the media and
returns an I/O error without copying the staging buffer. The [owner
model](../checks/os-quiesce-storage-wait.c) covers that boundary for a
4 MiB request. Masking the interrupt, closing the card and handling a
failed close share the earliest observed stop deadline. Moving to another
shutdown class cannot extend that deadline. While identification is active,
the platform can refuse a reset. If time runs out, shutdown reports a
failure and keeps the DMA buffers and descriptors reserved. A failed read
alone provides no evidence that DMA stopped. The A733 manual (§11.3.8.27)
reserves `IDST[16:13]`. Before reset, `RX_INT` can corroborate the
return of every descriptor to the host. Only the final descriptor has
`DIC` clear so only its completion can set that status bit (Table 11-3).
Physical DMA retirement after an interrupted read remains unverified.
[Platform retention](../drivers/storage/a733_mmc_platform.c) ·
[Owner cleanup](../apps/os/large_sd.c)

`sunxi_mmc_read` checks the card range and command size. DMA requires a
64-byte-aligned buffer outside the controller state and descriptor list.
A 4 MiB read uses 1,024 data descriptors and one zero slot in the owner's
2,041-slot list. The controller sends **CMD17** for one block and **CMD18**
with automatic stop for more.

1. **Before the command** (`command_step` cases 0 and 1): wait until the controller is idle and DAT0 is not busy; acknowledge stale status; reset the FIFO, the DMA interface and the IDMAC; program the block size and byte count; set the read threshold (tuned modes); set `A12A` to 0 when there is an automatic stop.
2. **The chain** (`dma_start`): write `FTRGL`, `DLBA` and clear `IDST`, build the descriptors, fence, **clean** the buffer's cache lines (`dma_sync` with `SUNXI_MMC_DMA_BEFORE`; the clean makes the lines safe for the controller to overwrite), enable DMA in `GCTRL`, and write `DMAC` `0x82` (fixed burst, IDMAC on).
3. **Completion.** In interrupt mode, the core arms `IMASK` for errors and the last event of the command (automatic stop for CMD18, data over for CMD17). Otherwise it polls `RINTSTS`. After command completion, data over and any automatic stop, `dma_closed` reads the uncached descriptors. The core waits for every `OWN` bit to clear and rejects the read if any descriptor reports `ERROR` (bit 30).
4. **After the command** (`command_step` case 3, `dma_finish`): require the controller idle and the FIFO empty, check the automatic stop's response, **invalidate** the buffer (`SUNXI_MMC_DMA_AFTER`), and return the buffer to the caller. No CMD13 follows a read, as in the board kernel's block driver, except after an open-ended CMD18 that reaches the card's last sector, whose `OUT_OF_RANGE` status is expected and ignored.
5. **What the caller may rely on.** When the state is `DONE`, the buffer holds exactly the requested sectors as the card sent them (`result.received` equals the byte count), and the buffer's cache lines are the memory's. A request that ends in `FAULT` leaves the buffer contents undefined.

**Errors in a read.** The core raises, with the source line of the check kept in `result.fault_line`: `SUNXI_MMC_CONTROLLER` for any `RINTSTS` error bit (response error or CRC, data CRC, response or data timeout, FIFO under- or overrun, command busy, start-bit or end-bit error; mask `SUNXI_SMHC_ERRORS`, `0xbbc2`), for an IDMAC error (`IDST` bits 2, 4, 5, 9) and for a register that does not read back as written; `SUNXI_MMC_CARD` for an R1 status with an error bit (`CARD_ERRORS`, `0xffffa088`); `SUNXI_MMC_TIMEOUT` when the request deadline passes (`sunxi_mmc.c:time_ok`); `SUNXI_MMC_IO` when a register callback or the cache callback fails; `SUNXI_MMC_ADMISSION` when ownership of the card is lost. Section 7 says which are recoverable.

## 6. Write protocol

The OS issues writes of 1 to 2,040 blocks from a 64-byte-aligned source
through `sunxi_mmc_write_dma` (CMD25, descriptor DMA). The card must support
512-byte writes and class 4 commands, with whole-card write protection off.
Before the first command, the driver checks the request against the
**write authority** callback (`a733_storage_bounds_authority`, section 9).
The register filter checks the same ranges against the CMD25 arguments.

The sequence for one CMD25 piece (`sunxi_mmc.c:command_step` and `protocol`):

1. **CMD13** to confirm the card is in the transfer state and ready (`P_WRITE_PRE`).
2. **Registers.** Block size 512 and the byte count; `THLD` `512 << 16 | 4`; for a tuned card, the new-mode data phase of section 4; `A12A` 0; the chain, with the source cleaned (`DMA_BEFORE`).
3. **CMD25** with the automatic CMD12 (`AUTO`) and `WAIT`; the controller sends the blocks from the IDMAC. The command register is exactly `START | WAIT | AUTO_STOP | WRITE | DATA | CRC | RESP | 25`, which the register filter requires (`a733_storage_bounds.h:a733_storage_bounds_cmd25_ok`).
4. **The CRC status token.** After each 512-byte block the card answers on DAT0 with a five-bit token (start bit, three status bits, end bit): positive status means the block's CRC was good. The controller detects it (`CSDC`) and samples it with the same input circuit as read data. A token that is not seen sets `RINTSTS` bit 15 (end-bit error while transmitting); a negative token sets bit 7 (data CRC error). Both raise `SUNXI_MMC_CONTROLLER`.
5. **Busy.** After a block the card pulls DAT0 low while it programs. The core reads `STATUS` and waits on a one-shot timer while DAT0 stays busy. The timer starts at 100 microseconds and doubles to 2 ms (`sunxi_mmc.c:busy_wait`). The request budget covers the possible gaps between its blocks and the busy interval after automatic CMD12. The controller exposes the card-side byte counter for a completed transfer (A733 User Manual §11.3.8.19).
6. **The controller's write-busy timeout.** The controller times the card's busy period itself (`SMHC_WR_BUSY_TMOUT`, `0x15c`, default `0xffffff` card clocks: 112 ms at 150 MHz, 168 ms at 100 MHz, 336 ms at 50 MHz) and raises `RINTSTS` bit 18 when it expires. The board kernel's error mask does not contain bit 18 (`sunxi-mmc.h:215-218`). During a DMA write the core clears the bit, counts it in `result.busy_timeouts` and keeps waiting under item 5; in every other command bit 18 is a terminal error (`sunxi_mmc.c:interrupts`). A card whose 128 KiB piece takes longer than the limit to program is slow, not faulty: 15 timeouts were counted writing 512 MiB at 150 MHz (entry `1793692393910115727-f58db0e9`).
7. **After the data** (`protocol`, case `P_WRITE_DMA`): the data, the automatic CMD12 and the controller teardown are done. The core restores the tuned registers (section 4), then sends **CMD13** until the card reports ready for data in the transfer state; a card still programming (state 7) or not yet ready is polled again after 1 ms, and any other status is `SUNXI_MMC_CARD` (`P_WRITE_DMA_STATUS`). The source cache lines are invalidated after the transfer (`DMA_AFTER`).

**What the calls guarantee.**

- **Write supervision.** The OS uses one IDMAC descriptor per 512-byte block for writes. The returned descriptor prefix and SMHC FIFO occupancy give a lower bound on bytes that have left the FIFO. Each advance extends the caller's wait for one busy interval and the wire time across adjacent blocks. Stop, card-status polling and recovery have their own deadlines. Completion still requires CMD13 confirmation. [A733 User Manual V1.00](../sources.lock.json), §§11.3.8.16, 11.3.8.19 and 11.3.8.27.
- **`fwr_device.write` returns 1** only when the platform's result is ready, the core error is `SUNXI_MMC_OK` and `confirmed_blocks` equals the piece's block count (`large_sd.c:hw_write_piece`). That is: CMD25 and the automatic stop were accepted, the controller saw no error, DAT0 was released, and CMD13 reported the transfer state. The card reports it has finished programming those sectors. The service issues the sectors of one request in ascending order, and the card is assumed to program them in order, so a power cut during a piece leaves a prefix of its sectors.
- **A write that fails.** If the card faults the piece, the owner may write the same sectors again after a restart (section 7); the bounds that admitted the request still apply. The call returns 0 only when the ladder is exhausted or the platform is retained; the piece's sectors are then in an unknown state.
- **Nothing outside the admitted ranges is written.** The register filter admits CMD25 only when the whole sector range lies in a write range of the verified bounds object, checked at the moment of the command (`a733_storage_bounds_cmd25_ok`).

## 7. Errors and recovery

**Which errors are recoverable.** `sunxi_mmc.c:sunxi_mmc_recoverable` is true for a core in `FAULT` whose error is `SUNXI_MMC_CONTROLLER`, `SUNXI_MMC_CARD` or `SUNXI_MMC_TIMEOUT`, in the UHS-I profile, on reads and on writes. The platform then returns `A733_MMC_ERROR`. If the read may have enabled IDMAC,
the core refuses to restart while any descriptor still belongs to IDMAC.
The owner retires the session and keeps the buffer reserved.
A descriptor error invalidates the data but permits a retry once every
descriptor has returned to the host. Every other error (`IO`, `TIME`, `ADMISSION`, `VARIANT`, `UNSUPPORTED`, `SIGNAL`) is terminal: the platform retains its leases (`RETAINED`) and the card is left as it is. The failed request raises a failure note and the run ends in a watchdog reset, which returns the board to FEL with the card still at 1.8 V; the next run re-enters it (section 3).

**The restart.** `a733_mmc_platform.c:a733_mmc_platform_recover` implements the policy; the owner calls it from `large_sd.c:recover_blocking`.

- **First error since the last completed request:** identify again at the same ceiling, which tunes again (`SUNXI_MMC_MODE_RETUNE`).
- **Second error in a row:** identify again one mode lower (`SUNXI_MMC_MODE_ERRORS`): SDR104, SDR50, SDR25, SDR12. An error at SDR12 is final (`A733_MMC_INVALID`).
- **What the restart does** (`sunxi_mmc.c:sunxi_mmc_restart`, `restart_step`): soft-reset the controller and clear the DMA state; stop the clock with DAT0 masked (a card left programming holds it low); return the module to the identification clock; run the cold setup again. The identification then sends CMD0, which ends any programming state and returns the card to idle in every state without changing its signalling level, and re-enters at 1.8 V with no CMD11 (section 3). While the restart runs, the platform tolerates the level interrupt of the fault still pending in the GIC, and requires it clear afterwards (`a733_mmc_platform.c:gic_ok`).
- **Interrupt mode.** The platform refuses a restart while interrupt mode is on; the owner masks INTID 193 and leaves interrupt mode first (`large_sd.c:irq_suspend`), and enters it again after the restart (`irq_resume`).
- **The retry budget.** A request may use `A733_MMC_RECOVERIES` recoveries, 8: two per mode through SDR104, SDR50, SDR25 and SDR12, and the refusal at SDR12 (`include/a733_mmc_platform.h`; `checks/a733-mmc-uhs.c:recovery_budget` walks the ladder against the same constant). The owner repeats the request with the same sectors and data after each restart (`large_sd.c:hw_write_piece`, `read_blocking`), bounded also by the stop's bound once the OS stops.
- **A stepped-down mode persists.** A restart sets the core's ceiling to the lower mode (`sunxi_mmc.c:sunxi_mmc_restart`, `fresh.ceil1`), and the platform keeps it, so no later request climbs the ladder again. A new boot opens at SDR104 again.

## 8. Failure records and the report

A failure survives a watchdog reset only as two words in RTC memory: a value word and an aux field of 15 bits. The application's report (512 bytes, returned at a normal return) carries more. Each layout is defined here once.

**Failure note.** `apps/os/sd_owner.c:serve` raises it when a request fails, through `board_fail_note`: the site word is the call site with `aux << 16`, and the value is `sd_owner.c:diag_word`. The stage is in bits 5:0 of the value and the stage's detail in bits 31:6 (`apps/os/sd_note.h:os_sd_note_value`). `os_sd_diag[0..3]` hold the first stop (`large_sd.c:diag_set`; the first stop wins), readable at normal return through `ss_storage_diagnostic`. A failed open is noted the same way from `open_card`, before any waiting caller hears the failure; the return's quiesce then replaces that note with its own record (code 0x901, state `SD_FAILED`), so that record's value is also `diag_word` and the failing open stage survives the return. A failed identification (stage 7) uses its own layout, marked by bit 31 (`sd_owner.c:diag_word`): bits 7:0 what stage `ENTER_1V8` of a 1.8 V reopen found (`a733_mmc_platform.h:enter_obs`: bit 0 the SDR104 profile, 1 the PF power mode was 1 at the baseline, 2 the bank supply programmed at 1.8 V, 3 the card clock stopped, 4 the selector written, 5 the bank reported 1.8 V, 6 no report within 10 ms, 7 the voltage check failed after the step); 11:8 the platform stage; 14:12 the platform result; 20:16 the PF bank as the first open found it at its baseline (power mode `0x02000040` bits 11:10, voltage status `0x02000048` bits 11:10, selector `0x02000070` bit 0); 25:21 the same as the reopen found it; 30:26 the first open's selector register bits 5:1. The whole registers are kept in `os_sd_bank_first` and `os_sd_bank_reopen`.

| Stage | Meaning | Detail |
| --- | --- | --- |
| 1 to 12 | open: already open, PMIC service, descriptor memory, configure, native binding, platform init, identification, card query, interrupt registration (detail 1 platform, 2 or 3 GIC re-arm), 10 and 11 not used, GIC mask | open-stage layout: stage in 7:0, detail in 23:8, INTID 193 state (enabled, pending, active) before the mask in 26:24 and after in 30:28 |
| 20 to 24 | binding the write fence: preconditions, blob copy, blob parse, bounds verify (detail: object state), write binding | the card stays read-only; no note |
| 25 | the card's CID differs from the blob's | detail: the CID's last word; the card stays read-only; no note |
| 26 | the card's partition table gives no fence (section 9) | the card stays read-only; no note |
| 30, 31, 32, 35, 36 | a refused request: read start, read incomplete, read result, SD Status incomplete, SD Status result | result 2:0, `fault_why` 5:3, fault line 16:6, refused register 24:17, fault 25 (`large_sd.c:PLATX`) |
| 33, 34 | a write that was refused at its start (33) or ran out of retries (34) | below |
| 37 to 40 | a recovery that did not finish: restart refused, identification again, card query, interrupt re-armed | below |
| 41, 42 | the re-opening of a card found at 1.8 V: its read, its close | |

The detail for stage 6 is the line of the failed check in `drivers/storage/a733_mmc_platform.c` at the build's
revision. In the full SDK report, bits 63:32 of the detail also carry the classified refusal.
Its low byte identifies the check. The next byte gives the affected pin, the mask of active PF pins for a mux refusal,
or the provider status for a PMIC identity refusal. The platform checks bindings, descriptor memory, pin configuration and PMIC identity before its first
controller operation. The PMIC identity query reads the immutable lifetime and the atomic provider fault flag
while the PMIC owner can continue processing transactions.

- **Stages 33 and 34, detail** (`sd_note.h:os_sd_where_detail`, 26 bits): the `RINTSTS` bits 15:1 of both reads taken at the fault in 14:0; the bus timing in 16:15; the IDMAC descriptor reached in 22:17 (61 for slot 61 or above, 62 unreadable, 63 outside the list); the core error, clamped to 7, in 25:23. **Aux** (`os_sd_where_aux`): the 512-byte blocks the card side had taken, `SMHC_TBC0 / 512`, saturated to 511, in 8:0; the IDMAC error bits (`sunxi_mmc.h:sunxi_mmc_idst4`: fatal bus error, descriptor unavailable, card-error summary, abnormal summary) in 12:9; the piece's size class (0 for one sector, 1 for two to 32, 2 for 33 to 255, 3 for 256 or more) in 14:13. The core reads `TBC0` (`0x48`), `TBC1` (`0x4c`) and the current host descriptor (`0x90`) in `sunxi_mmc.c:write_where`.
- **Stages 37 to 40, value** (`sd_note.h:os_sd_first_fault`, the boot's first fault): `RINTSTS` bits 15:2 of both reads in 13:0; bit 18 (write-busy timeout) in bit 14; the source line of the check that raised the fault (`result.fault_line`, `sunxi_mmc.c:fault_at`) in 25:15. **Aux** (`os_sd_recover_aux`): the platform's result in 2:0 and its fault flag in 3; the `board_live` refusal bits (fatal in 4, service window in 5; 6 is zero in the OS image) in 6:4; the owner's lifetime deadline passed in 7 (zero in the OS image, whose owner configures none); the first fault's size class in 9:8 and IDMAC bits in 13:10; in 14, whether the loop ended on a platform result and not on `board_live()` or the lifetime. The aux of the first stop is kept (`large_sd.c:write_fail` does not overwrite it).

**Owner space word.** `ss_storage_owner_space` reports the address space the storage owner's first instruction ran in: bits 1:0 are 1 for the kernel's table, 2 for another table and 0 before the owner has run, and bit 2 is set when the owner's task tag was not null there. The storage-write-test report carries it in bits 34:32 of `app_core`, and `host.py` decodes it as `owner_space`. An owner that starts in an application's table is the creation race that `include/os_space.h` describes.

**PF bank word.** `ss_storage_pf_bank` reports the PF bank on a passing open as well as a failed one: bits 4:0 the first open's baseline (power mode, voltage status, selector, as in the stage-7 record), 9:5 the reopen's, 12:10 the open's withstand-field record (bit 12 set when the open moved a fixed field to adaptive, 11:10 the field found) and 16:13 the close's (bit 16 set once a close completed, bit 15 set if the field was still adaptive by the open's write, 14:13 the field then). The storage-write-test report carries it in bits 51:35 of `app_core`, and `host.py` decodes it as `pf_bank`. On a switchable board that found `00`, a pass with a close reads `open_set` true, `open_found` 0, `closed` true, `close_adaptive` false and `close_field` 0.

**Report words.** `ss_storage_mode` returns `os_sd_mode[5]` (`large_sd.c:record_mode`), which `apps/storage-write-test/host.py:decode_mode` decodes as `sd_mode`:

- Word 0: bit 0 valid; 7:4 the card timing; 8 the card signals 1.8 V; 15:12 the UHS-I outcome (`sunxi_mmc_uhs_outcome`); 23:20 the mode steps taken; 31:28 the ceiling; 32 the card was re-entered with no CMD11; 36 the owner opened the platform a second time; 47:40 the recovery restarts.
- Word 1: the card clock in Hz.
- Word 2: 7:0 the sample delay; 15:8 the window start; 23:16 its width; 31:24 the group 1 support bits; 32 S18A; 47:40 the write-busy timeouts waited out, saturating at 255 (`busy_timeouts`). Bits 55:48 give the start of the 200 MHz tuning window, 62:56 its width, and 63 whether that sweep completed.
- Word 3: the first four mode-log steps in 31:0, one byte each (from in 1:0, to in 3:2, reason in 7:4); in 63:32, 16 bits for each of the first two faults (first in 47:32, second in 63:48): the card-side blocks in 8:0, the IDMAC error bits in 12:9, the piece's size class in 14:13.
- Word 4: 32 bits for each of the first two faults the recovery acted on: the core error in 3:0, the protocol step in 9:4, `RINTSTS` bits 15:0 in 25:10, the descriptor in 31:26 (`sd_note.h:os_sd_fault_events`); `decode_mode` returns them as `faults`.

The same file's `decode` also returns the write rate, the flush latency percentiles, the wear counters and the owner task's busy time; `failures` applies the pass rule, and `guard_stop` accepts a write that ended at its time guard after a clean sync and close.

## 9. Write admission

An image cannot write until the owner holds a **bounds blob**, an object that names the card and the sectors that may be written. An OS image builds it from the card itself: the SD0 owner reads the card's CID and partition table and binds the write fence (`include/a733_storage_fence.h`, `drivers/storage/a733_storage_fence.c`), which admits the FAT32 partition from sector 139,264 and, during an explicit boot update, the window of one boot target. Other images take a blob that the runner admits only for a card and an image the coordinator has approved (`tools/storage_bounds.py:admit`); the owner verifies it again on the card (`large_sd.c:hw_enable_writes`).

- **The bench card.** On a card boot the storage service is the partition's one writer. On a bench boot the OS volume is in DRAM and nothing opens the card, so one application may open it as a block device with `ss_card_open` (`include/sunstone_storage.h`, `apps/os/sd_owner.c`); on a card boot the call returns `-EBUSY`. Every write passes the fence. `ss_card_boot_begin(target, first, sectors)` opens the window of slot A, slot B or the monitor package (TOC1 at 32,800..40,959): the target's header sector and a payload range inside its area, until `ss_card_boot_end`. Sector 0 and the first stage (16..497) are never writable from the OS: the first stage's gate is what returns a failed boot to FEL. The runner admits an image whose application calls `ss_card_open` only with `--storage-write` on the port's listed scratch card with its coordinator record, and one that calls `ss_card_boot_begin` only when that record sets `boot_area` and the card has its restore point (`tools/storage_bounds.py:admit_os`). `apps/card-install` installs a slot, stage 2 and the card's files this way ([boot-slots.md](boot-slots.md#on-the-bench)); `apps/storage-write-test` measures the partition.

- **The blob** (`include/a733_storage_bounds.h`, `drivers/storage/a733_storage_bounds.c:a733_storage_bounds_parse`): an eight-byte magic, the counts of write ranges and backup ranges, a 32-byte SHA-256 digest, the ranges (each a first sector and a sector count, 64-bit), and the card's 16-byte CID. The owner copies it into private memory, re-hashes the copy on every use (`a733_storage_bounds_intact`), and refuses a blob whose CID is not the identified card's (stage 25). The OS builds only the scratch kind, as its fence; the restore-point kind is one of the runner's admission classes.
- **Valuable cards: restore point.** The magic `SSBW0003`. The digest covers the contents of the backup ranges as captured by a read-only probe before any write (`apps/sd-backup-probe`). `a733_storage_bounds_verify` reads the backup ranges from the card and requires the digest to match: the card still holds what was backed up, so the backup can undo the run. The first full capture of a card is its **restore point** and is never replaced (`tools/storage_bounds.py:register_restore_point`; the registry is `restore-points.json`, keyed by CID with the port). Every write run needs a fresh capture, blob and approval record, because a run changes the backed-up sectors.
- **Scratch cards: partition only.** The magic `SSBW0004`. The coordinator lists a card as a scratch card, one that holds nothing of value, with its CID, port and FAT32 partition in `scratch-cards.json`, and approves it once with a record per card. The blob holds one write range, the partition, no backup range and a zero digest, and verification reads nothing (`a733_storage_bounds_verify`, `scratch`). The register filter still admits CMD25 only inside the partition, and only for that CID. A scratch card is restored by reformatting its partition: mode 9 of `apps/storage-write-test` zeroes both FATs and the root cluster, sets FAT entries 0 to 2 and rewrites the FSInfo sector and the boot sector's label (`apps/storage-write-test/main.c:format_partition`). When bytes 16..31 of the mode input hold a nonzero first sector and sector count (`host.format_input`), mode 9 instead creates a new FAT32 volume at exactly that range, which must lie wholly inside the MBR's FAT32 partition and hold at least 65,525 clusters, or nothing is written. The new boot sector has the geometry of `mkfs.fat -F 32 -s 32 -R 32 -h first` (32 sectors per cluster, two FATs sized by the Microsoft formula, FSInfo at sector 1, backup boot sector at 6, backup FSInfo at 7). The reserved area holds 32 sectors and as many more as make the data area start on a boundary of the card's allocation unit, which the SD owner reads with ACMD13 (4 MiB on both boards' cards; 4 MiB when the card reports none, the largest unit an SDHC card may have). The card manages its flash in whole units, and the writer starts a large file's runs on unit boundaries only when some cluster starts on one (`fat32_rw.c`, `align_ok`). The volumes made before this rule start their data area off a unit boundary: by the geometry above for their ranges, at absolute sector 198,852 on the former 3-1 card and 169,040 on port 3-3's, neither a multiple of the 32-sector cluster. Mode 9 changes a volume only when it is run, and nothing reformats a card on its own. The FATs and root cluster are written first and the boot sector last, and the volume is mounted and unmounted at `first`. The MBR is not changed. Both ports have scratch assignments. The [replacement on 3-1](status/storage.md) has both slots installed. Its ordinary write approval covers FAT32 only. The boot records for the [former card](designs/card-boot.md#port-3-1s-card) do not apply to it.
- **Boot area and partition table.** The [native writer](../apps/sd-boot-write-probe/README.md) verifies the card identity and the digest of sector 0 and sectors 16 through 511 before binding a single write range. Boot extents require standing boot approval. Replacing the MBR requires [separate approval](../apps/sd-boot-write-probe/README.md#repartitioning-disposable-media) for the exact image, capture and layout. The OS write fence always excludes the partition table and first stage.
- **Bench write approval.** A bench OS write requires the runner's approval for the card's CID and exact capacity in
  512-byte sectors. The coordinator records capacity as `sectors` in `scratch-cards.json` from an independent card
  identification. The MBR supplies the partition bounds. The SD owner compares the approved identity before building
  the fence and on each reidentification. Recovery retires the open device if its identity changes or the controller
  cannot complete the restart. The owner refuses further reads and writes through that device.
- **Read-only open.** A card without matching bench approval or a valid fence opens read-only. `ss_card_open` returns 1
  with a device that can mount a clean FAT32 volume and refuses to recover a dirty one.
- **The FAT32 layer's own guard.** `fat32_rw.c:guard` allows writes only to both FATs, the FSInfo sector, and the data area at or after an optional floor, whatever the blob admits.

## 10. The FAT32 layer

`fat32_rw.c` is a write service for one FAT32 volume with 512-byte sectors, used by one task at a time (calls do not nest). A writer can overwrite bytes at any offset through the end of the file and append any extension. An append descriptor stays at the end.

A power cut can leave an in-place update partly written. The update preserves the chain and file size.
Reads on the same read-write descriptor include buffered edits. To publish a complete replacement in one
directory-entry switch, open with `SS_FILE_TRUNCATE` and sync or close.

The [FAT32 service](../include/fat32_rw.h) supports appends with `fwr_write` and edits with `fwr_overwrite`.
The [POSIX-like calls](../include/sunstone_fs.h) expose both through `ss_write`. Only appends support
`ss_write_nowait`, which copies bytes into the buffer without accessing the card.

The SDK allocates descriptor records and saved paths when files open. Writable
files use available caller-supplied buffers first and allocate backing from
the heap when those buffers are busy. FAT32 stores names in individual directory
entry sets, with at most 255 16-bit characters per component. The SDK walks these
components and accepts ASCII names. Opening a nested path uses the memory needed
to retain that path. [Microsoft FAT Specification, August 2005, page 33](https://academy.cba.mit.edu/classes/networking_communications/SD/FAT.pdf#page=33).

Pending FAT reservations use one record per contiguous run. A failed reservation
releases its new claims and leaves prior reservations available to the file.
A directory append that spans sectors writes the new end marker and subsequent
sectors before publishing the entry set at the old end marker. Dirty-volume
recovery clears entries left beyond the end marker by an interrupted append.

**The write order.** For appends and replacements, `fwr_write` copies bytes into the file's RAM buffer and returns; the card is not touched. The service writes in pieces that end on **allocation unit** boundaries (the card's erase and program unit, read with ACMD13 from the SD Status register; 4 MiB, 8,192 sectors, on both cards), so that the card never programs a partial unit more than it must (`fat32_rw.c:flush_data`, `flush_unit`, `dev_write`). Clusters for a file are reserved in memory in advance (`reserve`, `ensure_reserved`); the FAT does not change until a sync. `fwr_sync` (`fat32_rw.c:fwr_sync`) writes, in this order:

1. **The volume dirty flag**, before the first metadata write of a session: bit 27 of FAT entry 1 is cleared in FAT 1 and then in FAT 2 (`set_flag`, `begin_meta`).
2. **The data**, padded to a sector, into the reserved clusters. Those clusters are still free in the FAT, so a cut here loses only unsynced bytes (`flush_data`).
3. **The FAT chain** of the clusters that now hold data: the new entries in FAT 1 and then FAT 2, and then the link from the file's old last cluster to the first new cluster, FAT 1 and then FAT 2 (`chain_new`). The new chain is unreachable until the link is written, and the link is written after the chain is complete.
4. **The directory entry** with the new size and first cluster, in one sector write; a new file's entry is created here, at its first sync (`entry_create`, `entry_update`; for a replace, `publish_replace`).
5. **FSInfo and the clean flag**, only at `fwr_checkpoint` and `fwr_unmount`: the free count and next-free hint, then the clean flag set in FAT 2 and then FAT 1. Mount reads the flag from FAT 1, so FAT 1 is set to dirty first and set to clean last.

**What each call guarantees.**

- `fwr_write` returns: the bytes are in RAM. Nothing is on the card.
- `fwr_service` writes aligned data into reserved clusters on devices without write-behind. On the SD owner's device it polls the previous run and starts the next one with `write_start`. Each run ends at or before the next flush-unit boundary or ring wrap. The caller fills the free space in the ring and waits only when the ring is full. A successful `write_status` releases the completed bytes for reuse. One run is in flight per volume. Other device calls, transactions, sync and close wait for it in `settle` so metadata writes follow their data.
- `fwr_sync` returns: every byte accepted so far is on the card, the FAT chain is complete in both copies, and the directory entry holds the new size. The volume is still marked dirty and FSInfo may be stale.
- `fwr_close` is a sync, then the file is released. `fwr_unmount` and `fwr_checkpoint` finish with FSInfo and the clean flag. If an operation failed after it began to write the FAT or a directory, they leave the volume marked dirty, so that the next mount recovers it.
- **During an append or replacement**, a power cut preserves the data from the last completed sync. A cut before step 3 leaves the file as it was; a cut inside step 3 leaves entries no chain reaches; a cut before step 4 leaves a longer chain than the entry's size, or an orphan chain for a new file. The next mount sees the dirty flag and recovers.

**Why a cut preserves the previous or new size.** Each durable step is written only after the step it depends on has returned, and each step changes what a reader can reach in one sector write or not at all:
1. FAT[1]'s clean flag is cleared in FAT 1 and then FAT 2 before any other metadata write, so any volume whose metadata may be half written is marked dirty and the next mount recovers it.
2. File data goes to sectors that hold no synced bytes, with one exception: when the synced size ends inside a sector, the next bytes rewrite that sector with the synced ones in front, so those bytes depend on the card completing a one-sector write, as steps 1 and 4 do. Write-behind does not change that: a unit in flight is unreachable until step 4.
3. The chain is written next: the new entries, FAT 1 then FAT 2, and only then the link from the old tail to the first new cluster. Before the link, the new entries are an orphan chain; after it, the chain is whole.
4. The directory entry with the new size is one sector write, the commit. Before it the file has its old size; after it, the new size and a chain that already reaches it.
A cut therefore leaves the old size, with an orphan or too-long chain that recovery frees, or the new size with its data and chain. The unsynced tail of a write is absent, never torn: a size is published only after its bytes are on the card. The qualification application's marker protocol checks exactly this: a marker (the size an fsync has made durable) is appended to a second file only after the fsync returns, so after a cut the data file must be at least the last marker and every byte must be the stream (`apps/storage-fs-test/qualify.c:sfq_cut_writer`, `sfq_cut_check`).

**Interrupted writes on the card (port 3-3, runs `1796807350705575882-ab6a07e0` to `1796807608969171821-563dcda0`).** The writer streams with an fsync every 1 MiB (run 1) or 64 KiB (run 2) until the run's end, which ends in a watchdog reset with the board back at a fresh FEL. The next run mounted with recovery (the volume was dirty both times), found 33 markers (33 MiB) and 104 markers (6.5 MiB) with none bad, a data file exactly as long as the last marker, every byte equal to the stream, and accepted a new write. After the 64 KiB cut recovery freed 4 clusters: the cut had fallen between the chain and the directory entry of an fsync, and the old size held. The host model reaches the same result at every 13th sector write of a run (`checks/storage-fs-qualify.py`), with a mutant (a marker written before its data's fsync) caught as a lost size.

Recovery saves up to 256 parent directories. The OS and the bench image
builder allow files at that depth and refuse to create deeper directories.
The builder reserves short names before assigning aliases so both names
always select the same file, regardless of directory order.

**Recovery at mount.** `fwr_mount` validates the boot sector (512-byte sectors, power-of-two cluster size, one or two FATs, at least 65,525 clusters, FAT[0] media byte, FAT[1] not below the end-of-chain value) and, if the clean flag is clear and a recovery bitmap was supplied, calls `fat32_rw.c:recover`. Recovery walks the directory tree from the root, depth first and up to 256 directories deep, marking each cluster chain in a bitmap; truncates a chain that is longer than its entry's size needs (`mark_chain`) and a size that exceeds its chain (`entry_fix`); resets a file whose chain is empty to size 0 and deletes a directory whose chain is invalid; resolves an interrupted rename (the tagged entry is the source: delete it if its twin exists, else clear the tag); frees every cluster no entry claims; makes the two FAT copies equal; recounts the free clusters and rebuilds the next-free hint so allocation does not restart at the beginning of the FAT; writes FSInfo; and sets the clean flag. `FWR_NEEDS_RECOVERY` is returned when the volume is dirty and no bitmap was supplied. The interruption test on port 3-1 cut a run mid-flush and recovered a 40 MiB file with 1,536 bytes of metadata written (entries `1793635810117434075-86ece323`, `1793636210564944400-a065537e`).

## 11. Measured performance and limits

| Measurement | Result | Entry |
| --- | --- | --- |
| reads, 3.3 V, 50 MHz, per 128 KiB request (3-1) | 21.4 to 21.9 MB/s | `1793602100319385552-a0551753` |
| reads, SDR104 at 150 MHz, in the OS owner (3-3) | 46.5 and 46.8 MB/s, 0 mismatches over 440 MiB and 512 MiB | `1793689311355151182-d43861f7`, `1793692075400545011-09988217` |
| reads, SDR50 at 100 MHz and SDR25 at 50 MHz at 1.8 V (3-3) | 39.2 and 21.6 MB/s per request | `1793667245855934208-55d19b3c` |
| writes, 3.3 V, 50 MHz, 128 KiB pieces (3-1) | 14.7 MB/s flushed; flush p50 256 ms, p99 803 ms | `1793632378497932347-1618d4a8` |
| writes, SDR25 at 1.8 V (3-3) | 440,401,920 bytes at 9.8 MB/s (the ladder cost about four restarts) | `1793689196470444588-1be26413` |
| writes, SDR104 at 150 MHz (3-3) | 512 MiB in 42.0 s, 13.2 and 13.5 MB/s flushed, flush p50 326 to 336 ms, 0 restarts, 0 mode steps | `1793692002289431339-7dfb06bb`, `1793692393910115727-f58db0e9` |
| mount recovery after a cut (3-1) | 1,536 bytes of metadata written | `1793636210564944400-a065537e` |

**The file API on port 3-3.** With a 16 MiB ring and an 8 MB/s producer at 150 MHz, maximum write latency was
1.674 ms for 4 KiB calls, 66 µs for 64 KiB calls and 212 µs for 1 MiB calls. The corresponding 4 KiB deadline
overruns fell from six to three. The 1,000,003-byte reads reached 55.93 MB/s, up from 14.59 MB/s with cluster-by-cluster
reads. Both runs verified every byte and flushed the same data byte count. Ring wrap increased the flush count from
24 to 27 (entries `1796969115628439435-1749373b` and `1796969273047529685-aaf8bd4b`). At 200 MHz the same ring
workload verified 83,714,048 data bytes across 27 flushes, with 69.33 MB/s for odd-length reads and zero restarts
(entry `1796969450950308092-63ac2282`).

Size the write buffer for one flush unit plus the producer's rate times the longest observed flush. The 3-3 card
needed up to 0.71 s for a 4 MiB flush in the unpaced throughput run (entry `1796807181694947465-2b33dc47`). A smaller
buffer can block when the card is still programming the preceding unit.

**SDR104 read qualification.** On port 3-1 the verified 4.21 MB raw extent loaded at 66.76 MB/s at 150 MHz and
86.17 MB/s at 200 MHz, with windows of 43 and 31 taps (entries `1796968867766926421-343efdce` and
`1796969303782380014-8ee9ba71`). On port 3-3 the verified 512 MiB file loaded at 33.95 and 40.43 MB/s, with
windows of 49 and 34 (entries `1796968867759458001-6c36519f` and `1796969303767411811-16098c46`). The
vendor device tree uses 150 MHz for SDC0 (`sun60i-a733-orangepi-zero3w.dts:1644`). The OS requires a measured
window of at least 12 taps and retunes at 150 MHz after a narrow 200 MHz window.

**Limits.**

- **Interface and media rates.** The four-bit SDR104 bus can carry 75 MB/s at 150 MHz and 100 MB/s at 200 MHz.
  The latter is the card's nominal SDR104 transfer rate in the CSD (SD Physical Layer Simplified Specification
  9.10, section 5.3.3). The card speed class states a minimum write rate under the specification's conditions.
  It supplies no peak read rate. The port 3-3 scratch card has sustained 12.3 to 15.3 MB/s in write tests at
  150 MHz. The 200 MHz write qualification offered data at 8 MB/s and verified integrity.
- **Cards.** Port 3-3 is the qualified target for SDR104 writes. Port 3-1 passed SDR104 reads at both clocks.
- **One writing task per volume.** The owner's application mailbox holds one request, and a request posted while it holds another task's is refused (`sd_owner.c:post`); the FAT32 service has no lock (section 10). An application with several tasks that write must pass their writes to one task. Open work replaces this rule, in this order, as one change reviewed as a storage write: (1) a priority-inheriting mutex for each mounted volume (`struct ss_fs`, `drivers/storage/sunstone_fs.c`), held across each file call; (2) a first-in, first-out queue of requests in the owner in place of the single application mailbox, served one piece per request in turn; (3) the return's quiesce fails every queued request; (4) host checks with two writing tasks, and mutants that remove the lock or the queue.
- **Owner start on the board.** The owner created at OS start, the open's one result for several waiting tasks and the clean refusal of a second request are host- and QEMU-tested only. The board run that qualifies them is pending, because port 3-3 needs a replug: storage-write-test mode 6 (a read-only open that never enables writes) on port 3-3, predicted to match run `1794607200843702122-d2ed7876` (status 0, SDR104 at 150 MHz and 1.8 V, a clean return).
- **Not implemented.** DDR50, GPT, multiple volumes, a power cycle of the card, the busy-clear interrupt in place of the DAT0 timer.

## 12. How to test a change

**Host checks.** Run `python3 checks/<name>.py --output DIR` without a board. Some checks take `--evidence DIR` instead.

| Layer | Check |
| --- | --- |
| core, identification and modes | `checks/sunxi-mmc.py`, `checks/sunxi-mmc-uhs.py` (UHS-I switch, tuning, the mode ladder, the restart, the registers of every mode against the vendor source) |
| core, writes | `checks/sunxi-mmc-write.py` (CMD25 against a strict controller model: the register sequence, the chain, busy, the new-mode data phase, faults) |
| platform | `checks/a733-mmc-platform.py`, `a733-mmc-platform-write.py`, `a733-mmc-close-ready.py`, `a733-mmc-gic-irq.py`, `a733-mmc-adaptive-voltage.py`, `a733-mmc-sdc3.py` |
| read-only builds | `checks/sd-read-only.py` |
| admission | `checks/storage-card-identity.py` (blob, restore point, scratch card, CID), `checks/storage-bounds.py` |
| records | `checks/a733-mmc-uhs.c` (the failure words and the report fields) |
| FAT32 service | `checks/fat32-rw.py` (every write order, power-loss sweep at write boundaries, recovery), `checks/storage-write-guard.py` (the time guard, formatting), `checks/card-install.py` (resets at every write of an install) |
| fence | `checks/storage-fence.py` (the partition, and one boot target's window at a time), `checks/card-install.py` (the runner's admission of a card writer) |
| whole image | `checks/qemu-os-boot.py` (the storage-write image boots and opens the card in QEMU) |

The [landing tool](landing.md#integration-evidence) selects checks for the combined change.

**Building an image.** Configure with the cross toolchain and the dependency directories (see `checks/image_dependencies.py`, which prints them), then `-DSUNSTONE_A733_OS=ON -DSUNSTONE_APPLICATION=storage-write-test` and the scheduler options of `docs/os-image-history.md`, and build the target `sunstone-a733-os-storage-write-test`. The image is `sunstone-a733-os-storage-write-test.elf`.

**The file API on the board.** `apps/storage-fs-test` exercises the SDK file API. `checks/storage-fs-qualify.py` runs the same qualification code on a host card model and checks durability across power cuts. Build with `-DSUNSTONE_APPLICATION=storage-fs-test`. The input's name selects the mode: `/input/functional` (1), `/input/cut-write` (2), `/input/cut-check` (3), `/input/limits` (4) or `/input/paced` (5) (`apps/storage-fs-test/main.c`). Mode 1 runs the functional and throughput tests. Mode 2 writes until a power cut, and mode 3 checks recovery. Mode 4 checks concurrent open files and long paths. Mode 5 measures writes paced at 8 MB/s, including 1,003-byte records that vary the destination alignment, and verifies those records with 1,000,003-byte reads. `apps/storage-fs-test/host.py` decodes the 2,048-byte result. The application registers its write buffer from `ss_memory_acquire` after the SD owner checks the mapping in `hw_set_write_region`.

**A board test on the scratch card (port 3-3), worked.** The example reformats the card and writes the 512 MiB test file.

1. *Prediction first.* Write what the run should show, with the record's `reference` and hypothesis: for the format, `status 0`, `written_bytes 15,286,272`, SDR104 at 150 MHz, no restart and no fault.
2. *Inputs.* The mode input, which the application reads as `/input/mode` on the bench volume. The run carries no bounds input: the SD0 owner builds the write fence from the card's own partition table, and the runner names the card from the port's scratch-card listing (`tools/storage_bounds.py:admit_os`).

   ```python
   import sys
   sys.path[:0] = ['apps/storage-write-test']
   import host
   open('mode9.bin', 'wb').write(host.mode_input(9))            # 9 format, 0 create the file, 3 verify it
   ```
3. *Pre-flight.* `tools/board.py check --kind cpu-return --port 3-3 --storage-write --input mode=mode9.bin --state STATE --evidence DIR image.elf` runs the runner's own admission on the host.
4. *Submit.* The same arguments with `submit --worker NAME --no-wait --reference DOC#ANCHOR --hypothesis "…"`. The hypothesis states the predicted result, such as the mode record's fields and the file's size; the runner compares nothing with it, and the decode in step 5 gives the result that the coordinator reviews against it. The submission needs the coordinator's approval for the card (`scratch-cards.json` and `storage-card-<cid>.json` in the coordinator's directory) and for the image's new hypothesis text.
5. *Decode.* `python3 -c` with `host.decode(open('run/output.bin', 'rb').read()[:512])` from `apps/storage-write-test/host.py`, then `host.failures(...)`; a watchdog reset has no report, so read the failure note from `run/result.json` (`first_failure.value` and `aux`) with the tables of section 8.
6. *Record.* `tools/evidence.py add ENTRY --subsystem storage --verdict … --prediction … --conclusion … --measure …`, then `tools/evidence.py validate` and `sync --check`.
7. Repeat with mode 0 (the 512 MiB file), then mode 3 (the verify read, which needs the file to be exactly 512 MiB). A failed or interrupted run on the scratch card is undone by running mode 9 again.
