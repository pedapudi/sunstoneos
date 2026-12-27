# The microSD card path

The Orange Pi Zero 3W uses SMHC0 for microSD. Both boards passed SDR104 reads at
150 and 200 MHz. [Storage status](status/storage.md) distinguishes the cards,
write tests and boot paths. Before writing, keep a verified host backup unless
the owner explicitly released that card for erasure. Even released cards need
[boot recovery captures](boot-slots.md#owner-released-scratch-cards).

## 1. Hardware

The microSD slot connects to **SMHC0** (SD/MMC Host Controller 0), which must report hardware revision 5.3 or newer (`drivers/storage/sunxi_mmc.c:setup` rejects earlier revisions). Register offsets and bit fields live in `include/sunxi_smhc.h`, taken from the A733 User Manual, sections 11.3.8 and 11.3.9.

- **Registers.** SMHC0 is memory-mapped at `0x04020000` (`include/a733_mmc_platform.h:A733_MMC_BASE`). Key registers are `CMD` (`0x18`, starts a command), `RINTSTS` (`0x38`, raw interrupt status for completion and errors), `STATUS` (`0x3c`, FIFO fill level, command and data state machines, and DAT0 busy level, which the card pulls low while programming), `THLD` (`0x100`, card read and write thresholds), `NTSR` (`0x5c`, timing mode and sample phases), `DRV_DL` (`0x140`, output drive phases), `SAMP_DL` (`0x144`, input sample delay), and `CSDC` (`0x54`, CRC status-token detection).
- **Pins.** `PF0` through `PF5` carry the SD clock (`PF2`), command line, and four data lines, while `PF6` is the active-low card-detect input (`apps/os/large_sd.c:configure`, `os_large_sd_pins`). SunstoneOS configures `PF0` through `PF5` as function 2 (SDC0) with internal pull-up and drive strength code 1 (20 mA), and `PF6` as an input with pull-up. The vendor board kernel drives command and data at 10 mA and the clock at 30 mA (`sun60iw2p1.dtsi`, `sdc0_pins_a` and `sdc0_pins_f`). Testing those strengths on port 3-3 changed no outcome, so SunstoneOS retains 20 mA on all six pins.
- **Power supply and signalling voltage.** While the card is open, the platform holds three Power Management Integrated Circuit (PMIC) rails (`DCDC1`, `DC1SW2`, and `CLDO5` in `drivers/storage/a733_mmc_platform.c`, stages `RAIL` and `SUPPLIES`). The card's 3.3 V power rail is never cut while the OS runs, so once a card switches to 1.8 V signalling it remains at 1.8 V until board power is removed. The SoC controls the PF pin bank's signalling level through a selector bit at `0x02000070` bit 0 (`0` for 1.8 V, `1` for 3.3 V) and reads back the detected bank level at `0x02000048` bits 11:10 (`3` reports 1.8 V), driven by `a733_mmc_platform.c:core_sd_signal`.
- **Clocks.** SMHC0's module clock register is at `0x02002d00` and its bus gate and reset register is at `0x02002d0c` (`A733_MMC_MODULE`, `A733_MMC_BUS`). Bits 26:24 select the clock source and bits 4:0 select the linear divider. Because the SD card clock is always half the module clock in single-data-rate (SDR) mode, identification uses the 24 MHz oscillator divided by 30 (800 kHz module clock, 400 kHz card clock, `include/sunxi_mmc.h:SUNXI_MMC_MODULE_IDENT`). Data transfers use `PERI0_400M` divided by 4 through 32 (up to 50 MHz card clock), by 2 for 100 MHz (SDR50), or by 1 for 200 MHz (SDR104). The 150 MHz SDR104 point uses `PERI0_300M` (`PERI0_2X / 4`) divided by 1 after `a733_mmc_platform.c:peri300` confirms the parent PLL is locked and its gates are open.
- **Interrupt.** SMHC0 triggers Generic Interrupt Controller (GIC) Shared Peripheral Interrupt (SPI) 161, which maps to INTID 193 (`161 + 32`), level high (`apps/os/large_sd.c:os_sd_irq`). The platform requires INTID 193 to be masked at open (`a733_mmc_platform.c:masked`) and whenever the controller is not executing an interrupt-driven transfer (`gic_ok`). The SD owner unmasks INTID 193 only after identification completes and interrupt completion is armed (section 2).
- **Internal DMA (IDMAC).** SMHC0 includes a built-in DMA engine that transfers data directly between its FIFO and DRAM by walking a linked list of 16-byte descriptors in uncached memory (`include/sunxi_mmc.h:sunxi_mmc_dma_descriptor`). Each descriptor holds four 32-bit words (`config`, `size`, `buffer`, `next`), with `buffer` and `next` storing physical addresses shifted right by 2 bits (limiting DMA reach to 16 GiB, 34 bits). Flag bits in `config` are `OWN` (bit 31, set by CPU and cleared by IDMAC on completion), `CH` (bit 4, chained), `FD` (bit 3, first), `LD` (bit 2, last), and `DIC` (bit 1, suppress completion interrupt). One descriptor covers up to 4 KiB (`SUNXI_DES_SIZE_SDMMC_V5P3X`, board kernel `sunxi-mmc-v5p3x.c:55`). Reads use one descriptor per 4 KiB (up to 8 sectors), while OS writes use one descriptor per 512-byte sector so the owner can observe block-by-block progress. Every chain terminates with a zero descriptor. Because `OS_SD_SECTORS` is `255 * 8 = 2,040` sectors (`apps/os/sd_hw.h`), allocating 2,041 descriptors supports 2,040-sector writes (one slot per sector plus one zero slot) and up to 8,192-sector (4 MiB) reads (1,024 slots of 4 KiB plus one zero slot). Hardware byte count (`SMHC_BCNT`, 32 bits, A733 User Manual §11.3.8.6) caps any transfer at 8,388,607 whole 512-byte sectors (tighter than SD CMD23's [32-bit block count](https://www.sdcard.org/wp-content/themes/sdcard-org/dl.php?f=Part1PhysicalLayerSimplifiedSpecificationVer9.10Fin_20231201.pdf), §4.15). This driver ends multi-block transfers with automatic CMD12. `sunxi_mmc.c:dma_start` builds the chain and writes its base to `DLBA` (`0x84`). Data buffers live in cached DRAM, so the owner cleans or invalidates cache lines around every transfer (section 5). `FTRGL` (`0x40`) is programmed to `0x200700f8` (8-word bursts, receive watermark 7, transmit watermark 248), matching the board kernel's SDC0 setting (`sunxi-mmc.c:3630`).

### The PF bank's withstand mode across the boot chain

`GPIO_POW_MOD_SEL` (`0x02000040`) selects each pin bank's voltage-withstand mode, with the PF bank in bits 11:10 (A733 User Manual V1.00, section 18.14.6.2). Values `00` and `10` lock the bank to 3.3 V, `01` selects adaptive mode (following the detected supply voltage), and `11` locks it to 1.8 V. The register resets to `0x01155550`, placing PF in adaptive mode (`01`). `GPIO_POW_VAL` (`0x02000048`) bits 11:10 report the detected PF voltage (`10` for 3.3 V, `11` for 1.8 V), and `0x02000070` bit 0 selects the PF supply (`1` for 3.3 V, `0` for 1.8 V).

| Step | Vendor chain | SunstoneOS |
| --- | --- | --- |
| Boot ROM, card boot | The ROM computes the PIO base dynamically, so the literal scan in [brom-mmio.json](vendor-firmware/data/brom-mmio.json) does not capture its writes. | The same Boot ROM runs. |
| `boot0` board setup | Writes `0x01155550` to `0x02000040` when its condition routine `0x5d9f0` returns 1 (board setup `0x48fac`, literal pool `0x4902c`), returning PF to adaptive mode. | Skipped on the warm FEL path through the card gate. |
| Kernel pin control | On A733 (`SUNXI_PCTL_HW_TYPE_4`, mode select `0x40`, status `0x48`, PF switch `0x70`), `pinctrl-sun60iw2.c` sets `auto_power_source_switch`, causing `pinctrl-sunxi.c` to skip all mode-register writes under the assumption that boot firmware left PF adaptive. | When a board sets `a733_mmc_platform_config.pf_switchable` (`large_sd.c:configure`), `a733_mmc_platform.c:voltage` switches a fixed 3.3 V field (`00` or `10`, with status and selector at 3.3 V) to `01` at open, reads it back, and saves the original field (`pf_found`). Stage `CLOSE_WAIT` restores `pf_found` after the bank returns to 3.3 V. Boards with `pf_switchable = 0` leave the field untouched and stay at 3.3 V. |
| Kernel PF 1.8 V switch | `sunxi_power_auto_switch_pf` clears `0x70` once, polls `0x48` bit 10 every 100 µs up to 10 ms, waits 10 µs, and halts if the bank fails to switch. | `a733_mmc_platform.c:ENTER_1V8` (warm reopen) and `core_sd_signal` (first switch) clear `0x70` bit 0 once with the card clock stopped, poll `0x48` bits 11:10 for value 3 within 10 ms, and hold the clock stopped for 10 ms. Both require baseline PF mode `01` (inherited or set on a switchable board). On a fixed board with another mode, first open stays at 3.3 V and a 1.8 V reopen fails in `ENTER_1V8` without writing. |
| Supply rail | The board kernel reads the switchable 1.8 V/3.3 V PF supply rail without driving it. | The platform holds `CLDO5` and verifies it is programmed to 1.8 V before `ENTER_1V8`. |

On port 3-3 after installing the first-stage FEL gate, the open observed PF mode `00` (fixed 3.3 V), status `10` (3.3 V), and selector `1` on both the initial open and the reopen (run `1794594657134903775-717742af`, record value `0x83184c0d`). Before that installation on 11-12, the same reopen passed because PF mode was already `01`.

The native register filter (`a733_mmc_platform_native.c:pf_mode`) permits writes to `0x02000040` only from the open's owner task, only in the UHS-I profile on a switchable board, and only modifying bits 11:10 from `00` or `10` to `01` and back to the original value at close. A watchdog reset resets `0x02000040` to `01`. `checks/a733-mmc-uhs.c` verifies first open and reopen from both `00` and `10` on switchable and fixed boards, and `checks/sd-return-close.c` (lifetime variant 6) runs that sequence through the native filter with a reset injected at every poll.

## 2. Layers and ownership

The storage stack is split into five layers. Each layer has a single responsibility and calls only the layer directly beneath it.

| Layer | Source | Owns | Calls |
| --- | --- | --- | --- |
| SDK file API | `include/sunstone_fs.h`, `drivers/storage/sunstone_fs.c` | File descriptors and per-file RAM flush buffers | The FAT32 service |
| FAT32 service | `include/fat32_rw.h`, `drivers/storage/fat32_rw.c` | Volume geometry, crash-safe write ordering, and dirty-mount recovery | A block device (`struct fwr_device` with read, write, sector count, and AU) |
| OS owner | `apps/os/sd_owner.c`, `apps/os/large_sd.c` | The single task permitted to touch SMHC0, open orchestration, mode state, and recovery retries | The platform layer |
| Platform | `drivers/storage/a733_mmc_platform.c`, `a733_mmc_platform_native.c` | Clock, pin, and rail leases, PF voltage switching, GIC masking, register filter, and operation deadlines | The SD core |
| Core | `drivers/storage/sunxi_mmc.c` | SD/MMC protocol state machine and register sequencing via callbacks | Platform-supplied register callbacks |

- **Core.** `sunxi_mmc.c:sunxi_mmc_poll` advances a non-blocking protocol state machine (`command_step` for a single command and `protocol` for multi-command sequences) in bounded steps. It owns no hardware directly and accesses registers strictly through `struct sunxi_mmc_ops`. It exposes its state (`SUNXI_MMC_IDENTIFY`, `READY`, `READING`, `WRITING`, `DONE`, `FAULT`) and a wait hint (`sunxi_mmc_wait_hint` for immediate poll, interrupt, or timer) so the caller can sleep cleanly.
- **Platform.** `a733_mmc_platform.c` acquires clock, pin, and PMIC rail leases from OS providers, verifies invariants during open and restart (`running`), re-verifies leases and card presence before each transfer, and enforces absolute deadlines. Any failed check moves the platform to `RETAINED` (`fail_at`), keeping its leases locked and refusing all further work. Every register access passes through `a733_mmc_platform_native.c:a733_mmc_platform_native_address_selected`, which allows only SMHC0 registers used by the core and permits CMD25 and write-threshold writes only after a verified bounds object is bound (`a733_mmc_platform_native_bind_bounds`). Every OS image links this write path and controls write scope through the card write fence (section 9). Standalone read-only probes compile with `SUNXI_MMC_READ_ONLY`, omitting CMD25 completely (`checks/sd-read-only.py` verifies the linked binary).
- **OS owner.** A single FreeRTOS task (`sd-owner` in `apps/os/sd_owner.c`) executes all card operations because the native register filter authorizes only the opening task. It serves a single-slot request mailbox holding one caller request at a time, sizing write pieces from its registered DMA descriptor span. Callers block on a task notification while the owner works. `large_sd.c:os_sd_open_owner_device` initializes and opens the platform, `os_sd_open_owner` enables interrupt completion, and `os_sd_close_owner` restores clocks, pins, and rails at shutdown.
- **Owner startup and open.** `os_sd_start` creates `sd-owner` at boot. It waits
  for the first card request before opening the controller. A card boot makes
  that request during the storage worker's startup pass. The owner stores the
  result before setting a persistent event bit. The main task first uses its
  supervised OS wait and can fall back to the event bit. Other callers wait on
  the bit directly. A timeout returns 0. See `wait_ready` in
  [sd_owner.c](../apps/os/sd_owner.c) and the
  [open and request bounds](designs/sd-owner-events.md).
- **Main-task supervision and watchdog.** The OS supervisor (`apps/os/services.c`) stops renewing the hardware watchdog if the application's main task fails to report progress within its progress window (1 s by default, configurable via `ss_progress_window`). When the main task calls storage APIs, it waits inside its OS wait (`application.c:os_application_wait_unless` or `os_application_wait_ready`), telling the supervisor (`board_service_blocked_until`) it is legitimately waiting up to `OS_SD_OPEN_BOUND_US` or `request_bound_us` plus one window. Because requests live on the caller's stack until `sd-owner` finishes them, any hung request causes the main task to exceed its bound and triggers watchdog expiry one window later. Background tasks wait on notification index 1 without progress declarations.
- **Request bounds.** Each read attempt budgets 100 ms of card access time plus wire transfer time at the active clock and bus width. Each DMA write budgets up to 500 ms busy time per block plus 500 ms after automatic CMD12. Once an OS shutdown begins, every active operation is capped at the shutdown deadline (`large_sd.c:sd_deadline`, `os_stop_deadline_us`). [SD Physical Layer Simplified Specification 9.10 §§4.6.2.1 and 4.6.2.2](https://www.sdcard.org/wp-content/themes/sdcard-org/dl.php?f=Part1PhysicalLayerSimplifiedSpecificationVer9.10Fin_20231201.pdf)

  Identification and recovery bounds come from the 1 s ACMD41 initialization limit, controller reset/clock waits, and the finite CMD19 tuning sequence, plus GIC mask and re-arm waits for each recovery. The recovery ladder allows up to seven restarts and eight attempts, resetting the same-mode retry after any successful request. [SD Physical Layer Simplified Specification 9.10 §4.2.3](https://www.sdcard.org/wp-content/themes/sdcard-org/dl.php?f=Part1PhysicalLayerSimplifiedSpecificationVer9.10Fin_20231201.pdf)

  `apps/os/sd_hw.h` computes watchdog wait bounds per request kind, sizing file reads from `OS_SD_READ_SECTORS` at the slowest admitted 3.3 V fallback clock (6.25 MHz), including sector-0 reads for fence requests and command/AU crossings for write runs. The default `storage-write-test` run budgets 803 ms per 4 MiB flush (from the port 3-1 p99 in section 11) plus identification, recovery, and supervision margin, totaling about 124 s worst case inside the board runner's default 180 s limit.
- **Interrupt completion.** `large_sd.c:os_sd_irq` reads `MINTSTS`, accumulates bits for the core (`irq_taken`), writes them back to `RINTSTS` to acknowledge, and wakes `sd-owner`. `storage_wait.c:storage_wait_run` polls and sleeps on either the interrupt or a precise one-shot timer as directed by `sunxi_mmc_wait_hint`, using a recheck timer so a missed interrupt never hangs the owner.
- **Diagnostics.** `ss_storage_diagnostic` and `ss_storage_mode` (`include/sunstone_storage.h`) expose the failure and bus-mode records documented in section 8.

### The storage service

The [storage worker](../apps/os/storage.c) mounts the microSD partition on
card boot or the runner's writable FAT32 image in DRAM on bench boot. If the
card has no write fence, a clean volume can mount read-only. A dirty volume
needs writes and a recovery bitmap to mount.

The worker reads `/sunstone/boot.txt` (`/input/boot.txt` on the bench) before
starting device tasks. If the mount fails, it starts them with the defaults.
When the radio needs saved networks, the worker scans `/sunstone/wifi` for
valid names and 260-byte records. It wipes the stack record after each read,
clears the cluster buffer after the scan and requests a boot-sector read to
overwrite the card's staging buffer. It also loads the last join and locale
and releases the radio's wait even if the volume is absent.

The worker then publishes the result. [`ss_storage_mounted`](../include/sunstone_storage.h)
returns 2 for writable, 1 for read-only or a negative error. Applications, SSH,
shell commands and radio settings share the worker's file queue.

- **Free space.** `ss_storage_space` estimates space from cached free clusters
  and outstanding reservations. Check `available_known` and handle a full
  volume even when the estimate looks sufficient. Read-only mounts report zero.
- **Write buffers.** Files open without prior capacity declaration. Readers allocate only a descriptor and path. A writer's flush buffer allocates from the heap at 4 KiB (`SS_FS_FIRST_BUFFER`) and doubles as buffered data approaches half capacity (`grow` in `drivers/storage/sunstone_fs.c`, keeping `fwr_service` from flushing small files before sync or close), capping at `SS_FILE_WRITE_BUFFER_BYTES` (16 MiB, covering one 4 MiB AU in flight plus 12 MiB behind it). Closing the file frees its buffer. Shutdown flush budgets (`retire_bound`) sum actual grown buffer sizes. The SD owner copies storage-service flushes into its DMA bounce buffer (`large_sd.c:hw_write_piece`), whereas direct block clients using `ss_card_open` can register a zero-copy write region.
- **Clean checkpoint at idle.** When the queue drains with no open writer,
  the worker checkpoints a dirty writable volume. This saves a recovery scan
  at the next boot. With two FATs, a successful checkpoint writes FSInfo
  and two clean flags. The next metadata change writes two dirty flags.
  A failed checkpoint leaves recovery for the next mount.
- **Shutdown.** The volume stays mounted for SSH and shell use after an application exits. Only a commanded OS stop retires the service (`storage_quiesce_step`, class `QUEUES`), closing admission, draining accepted requests, closing open handles, and unmounting cleanly before the `DEVICES` class closes SD0.

The SD core also implements eMMC identification (`SUNXI_MMC_EMMC`, CMD1 via `P_MMC_QUERY` and `P_MMC_OCR` in `sunxi_mmc.c:protocol`), exercised only in host models because neither board populates eMMC.

## 3. Identification

Before issuing the first command, `sunxi_mmc.c:setup` verifies the SMHC version, soft-resets the controller, clears interrupt masks, initializes timing registers (`NTSR` old mode with zero phases, `CSDC = 3`, `DRV_DL` command 180 degrees and data 90 degrees, `SAMP_DL = 0x80`, maximum `TMOUT`), and starts the 400 kHz card clock with `MASK_DAT0` set. Every clock-update command sets `MASK_DAT0` (matching `sunxi_mmc_oclk_onoff` in the board kernel) so the controller latches new clock dividers even when a busy card holds DAT0 low.

`sunxi_mmc.c:protocol` then runs eight steps in sequence.

1. **CMD0 and CMD8.** Reset the card to idle with initialization clocks (CMD0), then check interface voltage and pattern `0x1aa` (CMD8). A mismatched pattern returns `SUNXI_MMC_UNSUPPORTED`.
2. **CMD55 and ACMD41.** Poll the Operating Conditions Register (OCR) roughly every 1 ms until the card reports ready within the deadline, requesting high capacity (`HCS`) and, in UHS-I when supported by the platform (`core_sd_signal`, `SUNXI_MMC_SIGNAL_QUERY`), 1.8 V signalling (`S18R`).
3. **CMD11.** Switch signalling voltage to 1.8 V if the card replied ready with `S18A` set (described below).
4. **CMD2, CMD3, CMD9, CMD7, CMD13.** Read the 128-bit Card Identification (CID, CMD2), fetch the Relative Card Address (RCA, CMD3), read the Card-Specific Data register (CSD, CMD9) to decode capacity (`sunxi_mmc_capacity`), select the card (CMD7), and poll status (CMD13) until it enters the transfer state.
5. **ACMD51 and ACMD6.** Read the SD Configuration Register (SCR, CMD55+ACMD51) to verify SD version and four-bit support (`SUNXI_MMC_UNSUPPORTED` otherwise), then switch to a four-bit bus (CMD55+ACMD6).
6. **CMD6.** Query and switch function group 1 (bus speed). At 3.3 V the core selects High Speed (function 1). At 1.8 V it selects SDR104 (function 3) when supported, permitted by the ceiling, and not busy, falling back to SDR50 (function 2) and then SDR25 (`P_SD_UHS_CHECK`, `P_SD_UHS_SET`).
7. **Clock change.** `sunxi_mmc.c:sd_clock` stops the card clock with `MASK_DAT0`, updates the module divider through the platform, writes the chosen mode's timing registers (section 4), and restarts the clock.
8. **Tuning and status.** Run CMD19 sample-delay tuning in SDR50 or SDR104, then confirm transfer readiness with CMD13 (`P_SD_MODE_STATUS`).

**The 1.8 V switch (CMD11).** A UHS-I card accepts CMD11 only immediately after setting `S18A` in ACMD41. In `sunxi_mmc.c:sd_signal`, the core checks DAT3 low, sends CMD11, stops the card clock with the voltage-switch update flag, invokes the platform to switch the PF bank to 1.8 V and poll status within 10 ms, holds the clock stopped for 10 ms, restarts the clock, and requires DAT3 high plus voltage-switch-done and command-done bits within 10 ms. Any failure after the card accepts CMD11 returns `SUNXI_MMC_SIGNAL`, leaving the card in an undefined voltage state until board power is cycled.

**Re-entering a card already at 1.8 V.** Because card power stays on across watchdog resets, a card previously switched to 1.8 V remains at 1.8 V after reset while the SoC's PF bank resets to 3.3 V. Under 3.3 V signalling, such a card answers CMD8 and ACMD41 with `S18A` clear, yet its CMD6 group 1 support field (status byte 13) advertises SDR50 or SDR104, which non-UHS cards never advertise (`include/sunxi_mmc.h:sunxi_mmc_card_found_at_1v8`). When `large_sd.c:os_sd_open_owner_device` detects that signature, it reads sector 0 once (satisfying platform close preconditions), closes the platform at 3.3 V, and reopens with `start_1v8 = 1` (`sunxi_mmc_reenter`). During re-entry, the platform switches PF to 1.8 V before opening the core, and the core issues CMD0 (which preserves 1.8 V signalling per SD spec §4.2.1), CMD8, and ACMD41 with `S18R` while skipping CMD11.

**Sample-delay tuning (CMD19).** At 100 MHz (SDR50) and 150 or 200 MHz (SDR104), the controller tunes its input sampling point across 64 software delay taps (`SAMP_DL` bits 5:0 with bit 7 set). The board kernel (`sunxi_mmc_execute_tuning` in `sunxi-mmc.c:2432-2640`) issues 20 CMD19 tuning blocks (`MMC_TUNING_RETRY_TIMES`) at every tap, requires all 20 64-byte blocks to match the fixed pattern, selects the first longest contiguous passing run of at least 12 taps (`TUNE_WINDOW`), and picks its midpoint `start + width / 2`. To speed up boot without weakening that criterion, `sunxi_mmc.c:tune_advance` runs one CMD19 per tap across all 64 taps, finds the midpoint of the longest run of at least 12, and then confirms all 12 taps centered on that midpoint with 20 repeats each (240 commands, 304 total, down from roughly 710 for a 34-tap window). If any confirmation block fails, it falls back to the full 20-repeat sweep across all 64 taps. If the single pass finds no 12-tap run, no full sweep can find one either. At 200 MHz, failing to find a 12-tap window keeps SDR104 selected and retries tuning at 150 MHz before stepping down to SDR50 or SDR25. Failed tuning commands recover using the vendor sequence (`sunxi_mmc.c:tune_recover`: controller reset, register restore, and clock update with `MASK_DAT0`). On port 3-3, the SDR104 window spanned taps 18 through 63 (midpoint 41, entry `1793692075400545011-09988217`), and SDR50 passed all 64 taps (midpoint 32).

**Waiting during open.** Because INTID 193 is armed only after identification succeeds (`large_sd.c:os_sd_open_owner`), identification and tuning poll using `sunxi_mmc_wait_hint`. When the hint is `NONE` (command active on the bus), the owner yields (`taskYIELD`) and polls immediately. When the hint is `TIMER` (such as CMD0's 1 ms hold, ACMD41 intervals, DAT0 busy, or 100 µs tuning recovery), the owner sleeps via `sd_sleep`. Before the core enters `IDENTIFY`, the owner polls for up to 1 ms and then sleeps 1 ms so the PMIC task can service rail requests. A single CMD19 takes about 1.5 µs on the wire at 200 MHz plus card access time (bounded by SD spec §4.2.4.5 at 40 commands per 150 ms) and platform register checks (`a733_mmc_platform.c:controller`). The boot log records `card tuning started` and `card identified` milestones to time tuning directly.

## 4. Modes

The OS owner opens SMHC0 in the UHS-I profile (`SUNXI_MMC_SD_UHS_SDR104`), automatically negotiating the fastest mode supported by card, platform, and ceiling. `card.timing` encodes the mode (`3` SDR104, `2` SDR50, `1` SDR25 or High Speed, `0` SDR12 or Default Speed). Boot-time readers (stage 2 and the default probes) use 3.3 V profiles with fixed register tables.

By default (`SUNSTONE_A733_OS_SD_SDR104_200=ON`), the OS selects a 400 MHz module clock (`PERI0_400M / 1`, CCU mux value 1 per A733 User Manual V1.00 §4.1.6.128) for 200 MHz SDR104 (A733 Datasheet V0.93 §3.2.3 and Table 5-16). Configure `-DSUNSTONE_A733_OS_SD_SDR104_200=OFF` to start SDR104 at 150 MHz (`PERI0_300M / 1`). Before attempting 200 MHz, the platform verifies that the qualified 150 MHz parent is also available so fallback works, and once 200 MHz fails tuning in an open it stays disabled during recovery for that open.

Timing values match the pinned board kernel files checked by `checks/sunxi-mmc-uhs.py`, namely `sunxi-mmc.c`, `sunxi-mmc.h`, and `sunxi-mmc-v5p3x.c` under `bsp/drivers/mmc/`, plus `sunxi-mmc-v4p5x.c` (containing the `v4p6x` method) under `mmc-sdc3/`. In the vendor driver, SDC0 starts in `v5p3x` and switches permanently to `v4p6x` once tuning runs. `checks/sunxi-mmc-uhs.py` parses those pinned files and `checks/sunxi-mmc-uhs.c` checks every mode's registers against them.

| Mode | Voltage | Module clock and card clock | Timing registers for reads | Timing registers for writes | Vendor source |
| --- | --- | --- | --- | --- | --- |
| Identification | 3.3 V or 1.8 V | 24 MHz / 30 = 800 kHz, card 400 kHz | `NTSR` old mode (bit 31 clear), phases 0, `DRV_DL` cmd 180 and data 90, `SAMP_DL` `0x80` (delay 0), `CSDC` 3 | Same | `sunxi-mmc-v5p3x.c:820-828` (400 kHz), `:610-630` (`CSDC`) |
| DS (Default Speed) | 3.3 V | 400 MHz / 8 = 50 MHz, card 25 MHz | `NTSR` bit 31 set, phases 0, `DRV_DL` cmd 180 and data 90, `SAMP_DL` `0x80`, read threshold off | Same, with write threshold per CMD25 | `sunxi-mmc-v5p3x.c:829-837` (26 MHz) |
| HS (High Speed) | 3.3 V | 400 MHz / 4 = 100 MHz, card 50 MHz | `NTSR` `0x80000110` (bit 31 set, data and cmd phase 1), `DRV_DL` cmd and data 180, `SAMP_DL` `0x80`, read threshold off | Same | `sunxi-mmc-v5p3x.c:838-846` (52 MHz) |
| SDR12 | 1.8 V | Same as DS | Same as DS | Same as DS | Same as DS |
| SDR25 | 1.8 V | Same as HS | Same as HS | Same as HS | Same as HS |
| SDR50 | 1.8 V | 400 MHz / 2 = 200 MHz, card 100 MHz | `NTSR` old mode, phases 0, `DRV_DL` cmd and data 180, `SAMP_DL` `0x80` plus tuned delay, 512-byte read threshold on | Temporary new-mode switch (below) | `sunxi-mmc-v4p5x.c:302-306`, `:810-814`, `:425-429`, `:854-908` |
| SDR104 (150 MHz) | 1.8 V | 300 MHz / 1 = 300 MHz, card 150 MHz | Same as SDR50 | Temporary new-mode switch (below) | Same as SDR50 |
| SDR104 (200 MHz) | 1.8 V | 400 MHz / 1 = 400 MHz, card 200 MHz | Same as SDR50 | Temporary new-mode switch (below) | A733 Datasheet Table 5-16 |

- **Common registers.** Across all modes, `CSDC` is `3`, `EDSD` bit 31 is clear, `FTRGL` is `0x200700f8`, bus width is 4-bit after identification, `TMOUT` is set to maximum outside tuning, and `A12A` (automatic CMD12 argument) is `0`.
- **Card thresholds (`THLD`).** In tuned modes (SDR50 and SDR104), reads enable the card read threshold (`THLD = block << 16 | 1`), matching `thld_ctl` (`sunxi-mmc-v4p5x.c:854-908`). Every 512-byte CMD25 write sets `THLD = 512 << 16 | 4` (write threshold enabled, read threshold off, matching `sunxi-mmc-v5p3x.c:647-701`).
- **Tuned writes switch temporarily to new timing mode.** In old timing mode with the tuned read delay, SMHC0 misses the card's CRC status token at 100 MHz and 150 MHz (section 6). Therefore, during CMD25 on a tuned card, `sunxi_mmc.c` switches `NTSR` to new mode (bit 31 set) with sample phase `SUNXI_MMC_WRITE_NTSR_PHASE` (0, matching `sunxi-mmc-v5p3x.c:865-882` for 104 and 208 MHz) and `SAMP_DL = 0x80` (delay 0), and restores old mode plus `0x80 | tuned_delay` once data and automatic CMD12 finish (`P_WRITE_DMA`). By contrast, the vendor kernel writes in old mode and retries failures by incrementing `SAMP_DL` by 2 per retry (`sunxi-mmc-v4p5x.c:1026-1095`).
- **Mode switches.** `sunxi_mmc.c:sd_clock` stops the card clock, calls the platform to change the module divider, writes timing registers, and restarts the clock. `uhs_registers` reads back every tuned-mode register after writing it.

## 5. Read protocol

By default, the OS splits contiguous FAT32 reads into commands of at most 2,040 sectors (`OS_SD_SECTORS`, about 1 MiB). To use 4 MiB read commands (8,192 sectors), pass `-DCMAKE_C_FLAGS=-DOS_SD_READ_SECTORS=8192` to `tools/configure.py` in a separate build directory. `OS_SD_READ_SECTORS` accepts 1 through 8,192 sectors. The shared DMA bounce buffer is always at least 2,040 sectors for writes and expands when `OS_SD_READ_SECTORS` is larger. Stage 2 keeps its own fixed 128 KiB buffer.

Keeping the 2,040-sector default bounds individual request duration and saves 3 MiB plus 4 KiB of staging memory. On an 8 MiB extent on port 3-1 at 200 MHz, raising the limit to 8,192 sectors increased raw throughput by 2.50% across two passes per limit while raising the longest single request from 11.936 ms to 46.039 ms (both limits used the same 4 MiB buffer during comparison, [storage record `1797953275068285711-d82e101f`](evidence/storage.jsonl)). The [host controller model](../checks/sunxi-mmc-write-dma.c) tests DMA and cache handoff through 4 MiB, and the [owner model](../checks/os-quiesce-storage-wait.c) verifies that an 8,193-sector contiguous read issues five commands at 2,040 sectors and two at 8,192 sectors.

To run a read-only command-size comparison on hardware, build `large-region-test` with `-DCMAKE_C_FLAGS=-DOS_SD_READ_SECTORS=8192`. Capture a contiguous 16,384-sector (8 MiB) range with varied data using the [backup probe](../apps/sd-backup-probe/README.md) and decode it with the same `--ranges FIRST:16384` (because the probe report omits sector addresses), saving both JSON summary and binary backup. Pass both to [`sd_reference(summary, backup)`](../apps/large-region-test/host.py), which checks the backup digest, continuity, and card capacity, then save the output as the bench input (`--input sd-read=PATH`) without write approval. [The diagnostic](../apps/large-region-test/sd-read.c) calls [`ss_card_open_read_only`](../include/sunstone_storage.h), which rejects write-approved bench boots or insufficient `OS_SD_READ_SECTORS` before opening, reads sector 0 once outside timed loops so the platform can close cleanly even on CID mismatch, verifies card identity, runs four passes (`2040`, `8192`, `8192`, `2040`), and compares every byte against the input outside timing windows. Check results with `failures(decode(payload), reference)`.

If an OS stop arrives while read recovery is re-identifying the card, the owner closes admission, retires the media (`SD_MEDIA_RETIRED`), and returns an I/O error without copying the staging buffer ([owner model](../checks/os-quiesce-storage-wait.c)). Masking the interrupt, closing the controller, and retaining on failure all share the earliest observed stop deadline so moving between shutdown classes cannot extend it. While identification is active, the platform can refuse a reset, and if the deadline expires shutdown reports failure while keeping DMA buffers and descriptors permanently reserved. A failed read alone does not prove IDMAC stopped. The A733 manual (§11.3.8.27) reserves `IDST[16:13]`, and because only the last descriptor clears `DIC` (Table 11-3), `RX_INT` can corroborate descriptor return before reset. Physical DMA retirement after an interrupted read remains unverified on hardware ([platform retention](../drivers/storage/a733_mmc_platform.c), [owner cleanup](../apps/os/large_sd.c)).

`sunxi_mmc_read` validates card bounds and command length, requiring a 64-byte-aligned buffer outside controller and descriptor memory. A 4 MiB read uses 1,024 data descriptors plus one zero slot inside the owner's 2,041-slot descriptor list. The core issues **CMD17** for one sector and **CMD18** with automatic stop for multiple sectors.

1. **Pre-command setup** (`command_step` cases 0 and 1). Wait for controller idle and DAT0 not busy, clear stale status, reset FIFO, DMA interface, and IDMAC, program block size (512) and byte count, enable read threshold in tuned modes, and set `A12A = 0` for automatic stop.
2. **Descriptor chain and cache clean** (`dma_start`). Program `FTRGL` and `DLBA`, clear `IDST`, populate descriptors, issue a memory barrier, **clean** the destination buffer's cache lines (`SUNXI_MMC_DMA_BEFORE` so dirty CPU lines cannot later overwrite incoming DMA bytes), enable DMA in `GCTRL`, and write `DMAC = 0x82` (fixed burst, IDMAC enabled).
3. **Completion.** In interrupt mode, the core arms `IMASK` for errors plus the terminal event (automatic stop for CMD18, data over for CMD17). Otherwise it polls `RINTSTS`. Once command, data, and stop complete, `dma_closed` inspects the uncached descriptors, waiting for every `OWN` bit to clear and rejecting the read if any descriptor sets `ERROR` (bit 30).
4. **Teardown and invalidate** (`command_step` case 3, `dma_finish`). Require controller idle and FIFO empty, check the automatic stop response, **invalidate** the destination buffer (`SUNXI_MMC_DMA_AFTER`), and return the buffer. Like the board kernel, no CMD13 follows a read except after an open-ended CMD18 reaching the card's final sector, where `OUT_OF_RANGE` is expected and ignored.
5. **Postcondition.** When state reaches `DONE`, `result.received` equals the requested byte count and the caller's cached view holds the exact card data. On `FAULT`, buffer contents are undefined.

**Read error codes.** Every fault stores the source line in `result.fault_line` and sets `result.error`. `SUNXI_MMC_CONTROLLER` covers any `RINTSTS` error bit (`SUNXI_SMHC_ERRORS = 0xbbc2`, including response/data CRC or timeout, FIFO under/overrun, command busy, and start/end-bit errors), IDMAC errors (`IDST` bits 2, 4, 5, 9), or register read-back mismatch. `SUNXI_MMC_CARD` covers R1 card error bits (`CARD_ERRORS = 0xffffa088`). `SUNXI_MMC_TIMEOUT` indicates deadline expiry (`sunxi_mmc.c:time_ok`). `SUNXI_MMC_IO` indicates a register or cache-maintenance callback failure. `SUNXI_MMC_ADMISSION` indicates lost platform ownership or card removal. Section 7 explains which errors are recoverable.

## 6. Write protocol

The OS writes 1 to 2,040 sectors from a 64-byte-aligned buffer using `sunxi_mmc_write_dma` (CMD25 with descriptor DMA). The card must support 512-byte writes and class 4 commands with whole-card write protection clear. Before sending any command, the core queries the **write authority** callback (`a733_storage_bounds_authority`, section 9), and the native register filter independently checks CMD25 arguments against the same verified bounds.

One CMD25 piece executes seven steps (`sunxi_mmc.c:command_step` and `protocol`).

1. **CMD13 pre-check** (`P_WRITE_PRE`). Confirm the card is in the transfer state and ready for data.
2. **Register setup.** Set block size 512, byte count, `THLD = 512 << 16 | 4`, temporary new-mode timing on tuned cards (section 4), `A12A = 0`, and the descriptor chain with source cache lines cleaned (`SUNXI_MMC_DMA_BEFORE`).
3. **CMD25 issue.** Write `CMD` as `START | WAIT | AUTO_STOP | WRITE | DATA | CRC | RESP | 25`, the exact value enforced by `a733_storage_bounds.h:a733_storage_bounds_cmd25_ok`.
4. **CRC status token.** After each 512-byte block, the card replies on DAT0 with a five-bit token indicating whether the block CRC matched. `CSDC` detects the token through the read input path. A missed token sets `RINTSTS` bit 15 (transmit end-bit error) and a negative token sets bit 7 (data CRC error), both raising `SUNXI_MMC_CONTROLLER`.
5. **DAT0 busy wait.** While programming flash, the card holds DAT0 low. The core checks `STATUS` and sleeps on an exponential backoff timer starting at 100 µs and doubling up to 2 ms (`sunxi_mmc.c:busy_wait`). The request deadline covers inter-block programming gaps and post-CMD12 busy time. `SMHC_TBC0` exposes the card-side transferred byte count (A733 User Manual §11.3.8.19).
6. **Hardware write-busy timeout.** SMHC0 times card busy with `SMHC_WR_BUSY_TMOUT` (`0x15c`, default `0xffffff` card clocks, equal to 112 ms at 150 MHz, 168 ms at 100 MHz, and 336 ms at 50 MHz) and sets `RINTSTS` bit 18 on expiry. The board kernel excludes bit 18 from its error mask (`sunxi-mmc.h:215-218`). During a DMA write, the core clears bit 18, increments `result.busy_timeouts`, and continues waiting under step 5, while in all other commands bit 18 is fatal (`sunxi_mmc.c:interrupts`). Slow flash programming triggers this routinely on healthy cards (15 timeouts occurred while writing 512 MiB at 150 MHz, entry `1793692393910115727-f58db0e9`).
7. **Post-write confirmation** (`P_WRITE_DMA`, `P_WRITE_DMA_STATUS`). After data, automatic CMD12, and DMA teardown complete, the core restores tuned read registers (section 4), polls **CMD13** every 1 ms while the card reports programming (state 7) or not ready until it returns to transfer-ready (`SUNXI_MMC_CARD` on any other status), and runs `SUNXI_MMC_DMA_AFTER`.

**Write guarantees.**

- **Progress supervision.** Because OS writes allocate one IDMAC descriptor per 512-byte sector, completed descriptors minus FIFO occupancy provide a lower bound on bytes already transferred to the card. Each observed advance extends the main task's supervision wait by one busy interval plus wire time, while stop, CMD13 polling, and recovery carry their own bounds. Transfer completion still requires CMD13 confirmation ([A733 User Manual V1.00](../sources.lock.json), §§11.3.8.16, 11.3.8.19, 11.3.8.27).
- **Completion.** The SD owner's plain `fwr_device.write` always refuses the
  request. FAT32 uses classified writes or asynchronous write-behind
  ([sd_owner.c](../apps/os/sd_owner.c)). `hw_write_piece` requires all blocks
  confirmed, no controller error and CMD13 transfer-ready after DAT0 release.
- **Failure.** A recoverable transfer can retry the same buffer and sectors
  after re-identification. If a command failed after issue, the affected
  sectors may have changed. Ascending transfer order alone cannot establish
  which sectors persist after a power cut.
- **Bounds enforcement.** The register filter rejects any CMD25 whose sector range extends outside the verified bounds object (`a733_storage_bounds_cmd25_ok`).

## 7. Errors and recovery

**Recoverable vs terminal errors.** `sunxi_mmc.c:sunxi_mmc_recoverable` returns true when the core is in `FAULT` with error `SUNXI_MMC_CONTROLLER`, `SUNXI_MMC_CARD`, or `SUNXI_MMC_TIMEOUT` under the UHS-I profile on either reads or writes, causing the platform to return `A733_MMC_ERROR`. On a read that may have started IDMAC, the core refuses to restart if any descriptor still has `OWN` set, in which case the owner retires the session (`SD_MEDIA_RETIRED`) and keeps the DMA buffer reserved. A descriptor error invalidates the data while still permitting a retry once every descriptor returns to the host. All other errors (`IO`, `TIME`, `ADMISSION`, `VARIANT`, `UNSUPPORTED`, `SIGNAL`) are terminal, causing the platform to enter `RETAINED`, keep its leases locked, record a failure note, and let the watchdog reset the board back to FEL with the card still signalling at 1.8 V (the next boot re-enters at 1.8 V per section 3).

**Restart and speed-step ladder.** `a733_mmc_platform.c:a733_mmc_platform_recover` implements the recovery policy, invoked from `large_sd.c:recover_blocking`.

- **First error since the last completed request.** Re-identify at the current ceiling so SDR104 or SDR50 re-tunes (`SUNXI_MMC_MODE_RETUNE`).
- **Second consecutive error.** Re-identify one speed tier lower (`SUNXI_MMC_MODE_ERRORS`), stepping down through SDR104, SDR50, SDR25, and SDR12 (or High Speed to Default Speed at 3.3 V). An error at the lowest tier ends recovery with `A733_MMC_INVALID`.
- **Restart sequence** (`sunxi_mmc.c:sunxi_mmc_restart`, `restart_step`). Soft-reset SMHC0 and clear DMA state, stop the card clock with `MASK_DAT0` (because a programming card holds DAT0 low), return the module clock to the 800 kHz identification rate, and rerun cold setup. Re-identification sends CMD0 (aborting any in-progress programming without leaving 1.8 V) and re-enters at 1.8 V without CMD11 (section 3). During restart, the platform tolerates the fault's pending level interrupt in the GIC and requires it clear afterward (`a733_mmc_platform.c:gic_ok`).
- **Interrupt mode across restart.** Because the platform refuses restart while interrupt mode is active, the owner masks INTID 193 and exits interrupt mode first (`large_sd.c:irq_suspend`) and re-enables both after re-identification (`irq_resume`).
- **Retry budget.** One request may trigger up to `A733_MMC_RECOVERIES` (8) recoveries, covering two retries per tier across four UHS tiers down to the refusal at SDR12 (`include/a733_mmc_platform.h`, verified by `checks/a733-mmc-uhs.c:recovery_budget`). The owner retries the exact same sector range and buffer after each restart (`large_sd.c:hw_write_piece`, `read_blocking`), capped by any active shutdown deadline.
- **Sticky step-down.** Each step-down lowers the core's ceiling (`fresh.ceil1`), and the platform preserves that lower ceiling for all remaining transfers in the boot. The next boot starts at SDR104 again.

## 8. Failure records and the report

After a watchdog reset, only two fields survive in RTC breadcrumb memory (a 32-bit `value` word and a 15-bit `aux` field). On a normal return, the application's 512-byte report carries complete diagnostics.

**RTC failure note.** When a request fails, `apps/os/sd_owner.c:serve` calls `board_fail_note` with `aux << 16` packed into the site word and `sd_owner.c:diag_word` in `value` (stage in bits 5:0 and detail in bits 31:6 via `apps/os/sd_note.h:os_sd_note_value`). `os_sd_diag[0..3]` retains the first failure (`large_sd.c:diag_set`), readable via `ss_storage_diagnostic`. A failed open records `diag_word` in `open_card` before waking waiters, and quiesce (`0x901`, `SD_FAILED`) preserves that same `diag_word`.

A failed identification (stage 7) uses a dedicated `diag_word` layout flagged by bit 31. Bits 7:0 hold `ENTER_1V8` observations (`a733_mmc_platform.h:enter_obs`, with bit 0 SDR104 profile, bit 1 baseline PF mode was `01`, bit 2 bank rail programmed to 1.8 V, bit 3 card clock stopped, bit 4 selector written, bit 5 bank reported 1.8 V, bit 6 10 ms timeout without report, bit 7 post-step voltage check failed). Bits 11:8 hold the platform stage, bits 14:12 the platform result, bits 20:16 the baseline PF bank fields from the first open (`0x02000040` bits 11:10, `0x02000048` bits 11:10, `0x02000070` bit 0), bits 25:21 the same fields from the reopen, and bits 30:26 bits 5:1 of the first open's selector register. Full raw register snapshots remain in `os_sd_bank_first` and `os_sd_bank_reopen`.

| Stage | Meaning | Detail |
| --- | --- | --- |
| 1 to 12 | Open stages (1 already open, 2 PMIC wait, 3 descriptor/buffer allocation, 4 configure, 5 native binding, 6 platform init, 7 identification, 8 card query, 9 IRQ registration with detail 1 platform / 2 or 3 GIC re-arm, 10–11 unused, 12 GIC mask) | Stage in 7:0, detail in 23:8, INTID 193 `(enabled, pending, active)` before mask in 26:24 and after mask in 30:28 |
| 20 to 24 | Write-fence binding (20 preconditions, 21 blob copy, 22 parse, 23 verify with object state, 24 native bind) | Card stays read-only with no failure note |
| 25 | Card CID differs from bounds blob or bench proof | Last CID word (card stays read-only with no failure note) |
| 26 | Partition table provides no valid fence (section 9) | Card stays read-only with no failure note |
| 30, 31, 32, 35, 36 | Refused read or ACMD13 (30 read start, 31 read incomplete, 32 read take, 35 SD Status incomplete, 36 SD Status take) | `PLATX` layout (`result` 2:0, `fault_why` 5:3, fault line 16:6, refused register 24:17, fault flag 25) |
| 33, 34 | Write refused at start (33) or exhausted retries (34) | `os_sd_where_detail` and `os_sd_where_aux` (below) |
| 37 to 40 | Incomplete recovery (37 restart refused, 38 re-identification, 39 card query, 40 IRQ re-arm) | `os_sd_first_fault` and `os_sd_recover_aux` (below) |
| 41, 42 | Warm 1.8 V reopen (41 pre-close sector read, 42 platform close) | Platform status |

For stage 6 (`a733_mmc_platform_init_report`), bits 31:0 of detail hold the failing source line in `drivers/storage/a733_mmc_platform.c`, and bits 63:32 in the full SDK report carry the classified refusal (`enum a733_mmc_init_reason` in the low byte, with affected pin or PMIC status in the next byte). The platform validates bindings, descriptor memory, pins, and immutable PMIC identity before touching SMHC0 while the PMIC owner stays responsive.

- **Stages 33 and 34 (`sd_note.h:os_sd_where_detail`, `os_sd_where_aux`).** Detail (26 bits) packs `RINTSTS` bits 15:1 OR'd across both fault reads (14:0), bus timing (16:15), IDMAC descriptor reached (22:17, with 61 saturated, 62 unreadable, 63 out of range), and clamped core error (25:23). Aux (15 bits) packs card-side blocks `SMHC_TBC0 / 512` saturated to 511 (8:0), 4-bit IDMAC errors (`sunxi_mmc_idst4` in 12:9), and piece size class (14:13, where `0` = 1 sector, `1` = 2–32, `2` = 33–255, `3` = 256+). `sunxi_mmc.c:write_where` reads `TBC0` (`0x48`), `TBC1` (`0x4c`), and current host descriptor (`0x90`).
- **Stages 37 through 40 (`sd_note.h:os_sd_first_fault`, `os_sd_recover_aux`).** Value packs the boot's first fault (`RINTSTS` bits 15:2 in 13:0, bit 18 write-busy timeout in bit 14, `result.fault_line` in 25:15). Aux packs platform result (2:0), fault flag (3), `board_live` refusal bits (6:4), lifetime deadline flag (7, always zero in OS images), first-fault piece size class (9:8), IDMAC error bits (13:10), and whether the loop exited on a platform result (14). The first stop's aux is preserved without being overwritten (`large_sd.c:write_fail`).

**Owner address space (`ss_storage_owner_space`).** Bits 1:0 report the translation table active at `sd-owner`'s first instruction (`0` not run, `1` kernel table, `2` other table), and bit 2 reports whether its task tag was non-null. `storage-write-test` places this in `app_core` bits 34:32 (`host.py` field `owner_space`) to catch the creation race described in `include/os_space.h`.

**PF bank summary (`ss_storage_pf_bank`).** Bits 4:0 carry the first open's baseline PF fields, bits 9:5 the reopen's baseline, bits 12:10 the open's withstand record (bit 12 set if open switched a fixed field to adaptive, bits 11:10 the found field), and bits 16:13 the close record (bit 16 set once close completed, bit 15 set if still adaptive, bits 14:13 the field at close). `storage-write-test` packs this in `app_core` bits 51:35 (`host.py` field `pf_bank`).

**Bus-mode report (`ss_storage_mode`).** Returns `os_sd_mode[5]` (`large_sd.c:record_mode`), decoded as `sd_mode` by `apps/storage-write-test/host.py:decode_mode`.

- **Word 0.** Bit 0 valid, 7:4 card timing, 8 signalling at 1.8 V, 15:12 UHS-I outcome (`sunxi_mmc_uhs_outcome`), 23:20 total mode steps, 31:28 active ceiling, 32 re-entered without CMD11, 36 reopened after detecting 1.8 V, 47:40 recovery restarts.
- **Word 1.** Configured card clock in Hz.
- **Word 2.** 7:0 tuned sample delay, 15:8 window start, 23:16 window width, 31:24 CMD6 group 1 support bits, 32 `S18A`, 47:40 saturated count of waited write-busy timeouts (`busy_timeouts`), 55:48 200 MHz window start, 62:56 200 MHz window width, 63 200 MHz sweep completed.
- **Word 3.** First four mode-log steps in 31:0 (one byte each, packing `from` 1:0, `to` 3:2, `reason` 7:4), and two 16-bit fault-position records in 47:32 and 63:48 (`blocks` 8:0, `idst` 12:9, `piece` 14:13).
- **Word 4.** Two 32-bit fault records in 31:0 and 63:32 (`core_error` 3:0, `protocol` 9:4, `RINTSTS` 15:0 in 25:10, `descriptor` 31:26, built by `sd_note.h:os_sd_fault_events`).

`apps/storage-write-test/host.py:decode` also computes write throughput, flush latency percentiles, wear counters, and owner busy fraction, while `failures` and `guard_stop` evaluate pass criteria (accepting a clean time-guard stop after sync and close).

## 9. Write admission

Before SMHC0 can issue a write, the native register filter needs verified
bounds for the card identity (CID) and sector ranges. The
[OS fence](../drivers/storage/a733_storage_fence.c) requires a single FAT32
partition in the master boot record (MBR) starting at sector 139,264 or later.
The OS always excludes sector 0 and the first stage to preserve FEL recovery.

- **Card boot.** The storage worker owns the card. `ss_card_open` returns
  `-EBUSY`. File writes stay inside the admitted FAT32 partition. A
  [trial confirmation](boot-slots.md#try-a-candidate-on-a-working-image)
  lets the SD owner rewrite the running slot's header once. It checks
  both headers against the loader report and waits for a fresh supervisor
  decision. If the partition-only fence cannot be restored, the owner
  refuses further writes.
- **Bench boot.** One direct client can open the card. When the application
  links `ss_card_open`, [runner admission](../tools/storage_bounds.py) requires
  `--storage-write`, a scratch card listed for the port, and coordinator
  approval for that CID and port. The bench contract carries the approved CID
  and independently identified capacity in 512-byte sectors. The owner checks
  both before allowing writes and rechecks after recovery. An identity change
  retires the session. A successful `ss_card_open` returns 2 for writable or
  1 for read-only. For a read-only bench test without write approval, use
  [`ss_card_open_read_only`](../include/sunstone_storage.h).
- **Boot update.** Linking `ss_card_boot_begin` also requires `boot_area: true`
  and a registered restore point. Until `ss_card_boot_end`, the fence adds
  one target's header sector and payload range for slot A, slot B or the TOC1
  monitor package. See [bench installation](boot-slots.md#on-the-bench).
- **Backup verification.** [Version 3 bounds](../drivers/storage/a733_storage_bounds.c)
  (`SSBW0003`) require a fresh read of the backup sectors and a matching
  SHA-256 digest before binding writes. The OS builds version 4 bounds
  (`SSBW0004`) with no backup ranges. CID and range checks still apply.
  The [preservation rules](goal.md#preserve-recovery-and-storage) govern backups independently.

  **Mode 9 destroys the contents of the selected FAT32 volume.** Use it only
  for an approved scratch format. With zero range fields, the
  [formatter](../apps/storage-write-test/main.c) keeps the existing geometry,
  clears the FATs and root directory and updates the volume label and FSInfo.
  `host.format_input(first, count)` instead creates a volume within the MBR
  partition, with 32 sectors per cluster and at least 65,525 clusters. It aligns
  the data area to the card's allocation unit (4 MiB if unknown). It writes the
  primary boot sector last and checks mount and unmount. The MBR stays intact.
  The replacement card on 3-1 has an 8 MiB unit. Ordinary write approval
  covers only FAT32 and follows the card's identity.

- **Boot area and MBR writes.** The [standalone boot-area writer probe](../apps/sd-boot-write-probe/README.md) verifies CID and the SHA-256 of sectors `0:1` and `16:496` before binding a single write range. Boot extents need standing `boot_area` approval, while replacing the MBR requires [separate per-image wipe approval](../apps/sd-boot-write-probe/README.md#repartitioning-disposable-media).
- **FAT32 write guard.** Regardless of bounds, `fat32_rw.c:guard` allows writes only to both FATs, FSInfo, and the data area at or above any configured `write_floor`.

## 10. The FAT32 layer

`drivers/storage/fat32_rw.c` implements a single-threaded FAT32 write service for 512-byte sectors (calls do not nest). Writers can overwrite existing bytes up to file end and append extensions, while `SS_FILE_APPEND` descriptors always write at file end.

Reads on a read-write descriptor see buffered edits. For whole-file
replacement, open with `SS_FILE_TRUNCATE` (`FWR_O_REPLACE`) and sync or close.
[`ss_write_nowait`](../include/sunstone_fs.h) buffers appends in RAM and
returns `-ENOTSUP` away from file end.

`sunstone_fs.c` allocates file descriptors and saved paths on open, assigning write buffers from an optional caller pool first and falling back to the heap. FAT32 stores long filenames in directory entry sets supporting up to 255 16-bit characters per path component ([Microsoft FAT Specification, August 2005, page 33](https://academy.cba.mit.edu/classes/networking_communications/SD/FAT.pdf#page=33)), and the SDK accepts ASCII paths component by component. Pending cluster reservations use one record per contiguous run (`struct fwr_run`), rolling back new claims cleanly on failure. Multi-sector directory appends write the new end marker and trailing sectors before publishing the entry set over the old end marker, and dirty-mount recovery clears any entries left past the end marker after an interrupted append.

**Append and replacement ordering.** `fwr_write` buffers new data in RAM.
`fwr_service` can write it behind the caller, one run at a time, up to the
next allocation-unit boundary or ring wrap. In
[`sync_transaction`](../drivers/storage/fat32_rw.c), sync finishes data
writes before publishing the new file size.

1. `flush_data` drains pending data. New clusters are still reserved in RAM.
2. Before the first metadata change, `begin_meta` marks FAT 1 dirty, then FAT 2
   when present. `chain_new` writes new entries before linking the old tail.
3. The directory entry publishes the first cluster and size. A replacement
   frees the old chain only after this update.

Close syncs the file and releases it. Checkpoint or unmount updates FSInfo
and marks the volume clean, writing FAT 1 last because mount checks that copy.
Recovery can reclaim unreachable clusters or trim a chain to the recorded size.
This reasoning assumes ordered persistence and atomic sector writes. Appending
to a partially filled sector rewrites its existing bytes too. An in-place
overwrite can leave a mixture of old and new data.

**Reset evidence.** The [cut test](../apps/storage-fs-test/qualify.c) closes
and reopens the data file before writing a size marker to a second file.
After two watchdog resets on 3-3, the recovered files matched the last marker
and every byte verified. One recovery freed four clusters. The
[records](evidence/storage.jsonl) (`1796807437582117648-bbe6394c` and
`1796807608969171821-563dcda0`) leave physical power loss untested.

**Mount recovery (`fat32_rw.c:recover`).** `fwr_mount` validates the boot sector (512-byte sectors, power-of-two cluster size, 1 or 2 FATs, at least 65,525 clusters, valid `FAT[0]` and `FAT[1]`). If the clean bit is clear, mount returns `FWR_NEEDS_RECOVERY` when no recovery bitmap is supplied, or runs depth-first tree recovery up to 256 directories deep (both OS and bench image builder enforce that 256-level depth cap, and the builder reserves short names before aliases so long and short names always resolve identically). Recovery marks reachable clusters in the bitmap, trims chains longer than file size (`mark_chain`), clamps sizes exceeding their chain (`entry_fix`), resets empty-chain files to zero, deletes invalid directories, finishes interrupted renames (removing the tagged source if its twin exists or clearing the tag otherwise), frees unclaimed clusters, mirrors FAT 1 to FAT 2, rebuilds FSInfo free counts and next-free hint, and marks the volume clean. On port 3-1, cutting a run mid-flush recovered a 40 MiB file while writing 1,536 bytes of metadata (`1793635810117434075-86ece323`, `1793636210564944400-a065537e`).

## 11. Measured performance and limits

| Measurement | Result | Entry |
| --- | --- | --- |
| Reads, 3.3 V, 50 MHz, per 128 KiB request (3-1) | 21.4 to 21.9 MB/s | `1793602100319385552-a0551753` |
| Reads, SDR104 at 150 MHz, in the OS owner (3-3) | 46.5 and 46.8 MB/s, 0 mismatches over 440 MiB and 512 MiB | `1793689311355151182-d43861f7`, `1793692075400545011-09988217` |
| Reads, SDR50 at 100 MHz and SDR25 at 50 MHz at 1.8 V (3-3) | 39.2 and 21.6 MB/s per request | `1793667245855934208-55d19b3c` |
| Writes, 3.3 V, 50 MHz, 128 KiB pieces (3-1) | 14.7 MB/s flushed, flush p50 256 ms, p99 803 ms | `1793632378497932347-1618d4a8` |
| Writes, SDR25 at 1.8 V (3-3) | 440,401,920 bytes at 9.8 MB/s (about four recovery restarts) | `1793689196470444588-1be26413` |
| Writes, SDR104 at 150 MHz (3-3) | 512 MiB in 42.0 s, 13.2 and 13.5 MB/s flushed, flush p50 326 to 336 ms, 0 restarts, 0 mode steps | `1793692002289431339-7dfb06bb`, `1793692393910115727-f58db0e9` |
| Mount recovery after a cut (3-1) | 1,536 bytes of metadata written | `1793636210564944400-a065537e` |

**File API benchmarks on port 3-3.** Using a 16 MiB ring buffer and an 8 MB/s producer at 150 MHz, peak write latency was 1.674 ms for 4 KiB calls, 66 µs for 64 KiB calls, and 212 µs for 1 MiB calls, reducing 4 KiB deadline overruns from six to three. Sequential 1,000,003-byte reads reached 55.93 MB/s (up from 14.59 MB/s with cluster-by-cluster reads), verifying every byte across 27 flushes (ring wrapping increased flush count from 24 to 27, entries `1796969115628439435-1749373b` and `1796969273047529685-aaf8bd4b`). At 200 MHz, the same workload verified 83,714,048 bytes across 27 flushes with 69.33 MB/s odd-length reads and zero restarts (`1796969450950308092-63ac2282`).

Size write buffers to hold one flush AU plus the producer rate multiplied by the card's worst flush latency. On port 3-3, a 4 MiB flush took up to 0.71 s during unpaced writes (`1796807181694947465-2b33dc47`). Smaller buffers can stall the producer while the card finishes programming the preceding AU.

**SDR104 read qualification.** On port 3-1, a verified 4.21 MB raw extent loaded at 66.76 MB/s at 150 MHz (43-tap window) and 86.17 MB/s at 200 MHz (31-tap window, entries `1796968867766926421-343efdce` and `1796969303782380014-8ee9ba71`). On port 3-3, a verified 512 MiB file loaded at 33.95 MB/s at 150 MHz (49-tap window) and 40.43 MB/s at 200 MHz (34-tap window, entries `1796968867759458001-6c36519f` and `1796969303767411811-16098c46`). Although the vendor device tree caps SDC0 at 150 MHz (`sun60i-a733-orangepi-zero3w.dts:1644`), SunstoneOS starts at 200 MHz, requires at least a 12-tap window, and automatically falls back to 150 MHz if the 200 MHz window is too narrow.

**Limits and open work.**

- **Bus vs media rates.** Four-bit SDR104 wire bandwidth is 75 MB/s at 150 MHz and 100 MB/s at 200 MHz (the nominal CSD rate in SD Physical Layer 9.10 §5.3.3). Card speed classes bound minimum sequential write rates and specify no peak read rate. The port 3-3 scratch card sustained 12.3 to 15.3 MB/s writing at 150 MHz, and verified integrity at 8 MB/s offered load at 200 MHz.
- **Qualified board targets.** Port 3-3 is qualified for SDR104 FAT32 reads and writes at 150 MHz and 200 MHz. Port 3-1 passed SDR104 reads at both clocks, 200 MHz FAT32 formatting, and verified 64 KiB file creation and read-back across reset (`status/storage.md`).
- **Concurrency.** The storage worker serializes file API requests. Direct
  clients must serialize access themselves. The SD owner's single mailbox
  can refuse concurrent submissions.
- **Multi-waiter owner startup.** Single-client owner startup and bounded requests passed on port 3-3 (`1796717516668170210-162af04e`). Multi-waiter open fan-out and mailbox contention refusal are currently covered by host and QEMU tests (`checks/event-sd.py` cases 12–14).
- **Not implemented.** DDR50, GPT partition tables, multiple simultaneous volumes, physical card power-cycling, and using the controller's busy-clear interrupt in place of the DAT0 backoff timer.

## 12. How to test a change

**Host checks.** Run `python3 checks/<name>.py --output DIR` on the host without a board (some checks take `--evidence DIR`).

| Layer | Check |
| --- | --- |
| Core identification and modes | `checks/sunxi-mmc.py`, `checks/sunxi-mmc-uhs.py` (1.8 V switch, CMD19 tuning, mode ladder, restart, and vendor register comparison) |
| Core writes | `checks/sunxi-mmc-write.py` (CMD25 register sequence, descriptor chain, DAT0 busy, temporary new-mode timing, and faults) |
| Platform | `checks/a733-mmc-platform.py`, `a733-mmc-platform-write.py`, `a733-mmc-close-ready.py`, `a733-mmc-gic-irq.py`, `a733-mmc-adaptive-voltage.py`, `a733-mmc-sdc3.py` |
| Read-only builds | `checks/sd-read-only.py` |
| Admission | `checks/storage-card-identity.py` (bounds blobs, restore points, scratch cards, CID), `checks/storage-bounds.py` |
| Failure records | `checks/a733-mmc-uhs.c` (RTC failure words and report decoding) |
| FAT32 service | `checks/fat32-rw.py` (write ordering, power-loss sweep, mount recovery), `checks/storage-write-guard.py` (time guard and formatting), `checks/card-install.py` (resets at every install write) |
| Write fence | `checks/storage-fence.py` (partition floor and boot-window boundaries across 4 MiB and 8 MiB layouts) |
| Full OS image | `checks/qemu-os-boot.py` (boots the OS image and exercises card open under QEMU) |

Use the [landing tool](landing.md#integration-evidence) to select the full check set for an integrated change.

**Device checks.** Follow the [image build](os-image.md) and
[board runner](board-runner.md) procedures. Choose the application for the
storage path under test.

- [storage-fs-test](../apps/storage-fs-test/main.c) exercises the mounted
  file API. On a bench boot that volume is in DRAM. The input filename
  selects functional, paced, file-limit or reset checks.
- [storage-write-test](../apps/storage-write-test/host.py) opens the physical
  card on a bench boot. Use `mode_input(0)` to create the 512 MiB test file
  and `mode_input(3)` in a separate run to check its size and every byte.
  Both runs require the approved scratch card and `--storage-write`.
  Preserve failure evidence before recovery. Formatting is a separate
  destructive operation ([write admission](#9-write-admission)).
