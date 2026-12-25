# Completion checks in power, memory, storage, PCIe and USB drivers

This inventory audits completion boundaries across `drivers/clock`, `dram`,
`power`, `thermal`, `storage`, `pcie` and `usb` under
[the driver validation rules](driver-validation.md) and
[shared primary references](driver-completion-audit.md#shared-primary-references).
Register offsets are relative to the base stated in each row.

## Primary references

Cached paths are relative to `~/.cache/sunstoneos/sources/`. Manual references
use A733 User Manual V1.00 (§§4.1.4.4–5, 4.1.6, 4.2, 7.1.5–7, 11.3.6–8, 18.2–4,
18.11) and Linux citations use Orange Pi revision `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`.

| Reference | Identity and relevant location |
| --- | --- |
| CPU PLL | `board-kernel/ccu-sun60iw2-cpupll.c`, `ccu_nkmp.c`, `gpu-power/drivers/clk/sunxi-ng/ccu_common.c`, plus boot0 `0x2114`–`0x21b4` 20 µs N-to-UPDATE hold ([CPU clocks](cpu-clock.md)). |
| PCK | `gpu-power/drivers/pm_domain/pck600_domains.c` (SHA-256 `2d9c2b60b3b264d1732538815d12570e45386d30b280a1d0b4f5b9780bdc49ee`) and `gpu-isolation/pck600-trm.pdf`. |
| PMIC | U-Boot `b791be842935b27268ae3d00e943a9075495f30a` `drivers/sunxi_power/pmu_axp8191.c`, manual §18.11.10.4–5 ([power domains](power-domains.md), [CPU clocks](cpu-clock.md)). |
| NSI | `gpu-isolation/drivers/bus/sunxi-nsi.c` (`nsi_port_setmode/setpri/setio`, `nsi_pmu_*`, `__nsi_pmu_timer_store_v2`). |
| MMC | `radio-sdio/bsp/drivers/mmc/sunxi-mmc.c`, `sunxi-mmc-v5p3x.c`, manual §11.3.8 ([SD card](sd-card.md)). |
| PCIe | `pcie/kernel/bsp/drivers/pci/controller/allwinner/pcie-sunxi-rc.c` and `pcie-sunxi.h` (`WAIT_ATU=1` ms, `LINK_WAIT_MAX_RETRIE=20`). |
| Combo PHY | `pcie/kernel/bsp/drivers/phy/sunxi-cadence-combophy.c` (SHA-256 `84b5471d3b7bbb2ae247b75459135dff0a1d40eef9a2bb994df14eb799b5c082`). |
| USB0 | `usb-platform/bsp/drivers/usb/sunxi_usb/manager/usbc0_platform.c`, `usbc_phy.c`, `sunxi_udc_board.c` ([USB platform](usb-platform.md)). |
| USB host | xHCI 1.2 (`usb-host/xhci-1.2.txt`, §§4.2–4.3, 4.6, 4.9, 5.4–5.5) and `usb2-research/drivers/usb/dwc3/core.c`. |
| Type-C | [Type-C](typec.md), [PD sources](typec-pd-sources.json) and `typec-pd/drivers/usb/typec/tcpm/fusb302.c` (`fusb302_get_src_cc_status`, 50–100 µs comparator hold). |
| Thermal | `thermal/sunxi_thermal.c` (SHA-256 `e0b67fa2bbda72d9f226dd910560d9a31169f671b07383c95831edfbe2be2c02`, `sun60iw2_ths_init`). |

## Clock, power and thermal writes

| File and function | Register or operation | Completion assessment |
| --- | --- | --- |
| `clock/a733_cpu_clock.c` (`S_PARK`, `S_UPDATE`, `S_LOCK`, `S_UNPARK`) | CPU PLL `0x08870000` + domain page, `UPDATE` bit 26, `LOCK` bit 28, `N` bits 15:8, mux/dividers | Stages `N` with DSB, waits > 20 µs, requests `UPDATE`, polls `UPDATE` clear (10 ms bound) before verifying `N`, then waits three spaced `LOCK` samples (70 ms bound) and 20 µs settle. |
| Same, voltage phases | AXP8191 selector write via PMIC provider | Provider checks selector readback. CPU owner waits voltage ramp separately before raising frequency or releasing a lowered rail. |
| `power/a733_pmic.c` (`phase`, `await_status`, `transfer`, `P_WAIT_STOP`, `P_PUBLISH`) | S_TWI0 `0x07083000` (`DATA +8`, `CNTR +c`, `STATUS +10`) | Waits `INT_FLAG` and exact status on every phase, `M_STP` clear and `0xf8` idle on STOP, and exact selector readback before publishing. |
| `power/a733_power_domains.c` (`command`, `advance`, `status`, `verify`) | PCK `0x07060000 + id*0x1000` delays (`+170,+174,+c00,+c04,+c10`), policy `+0`, status `+8` (OFF=0/ON=8) | Programs delay row before transitions (ignoring read-only high bits on `+c10`), polls status under deadline and holds rail on pending/late OFF. Requires verified PMIC snapshots before ON. |
| `apps/os/thermal.c` (`ths_start`, `ths_update`, `ths_read`, `ths_stop`) | CCU `+fc0,+fe4`, THS `0x02522000`, W1C flags `+20..+2c`, IRQ 71 | Exact config readbacks, data-ready flags before reads, W1C flag clears, and GIC `RWP` checks on stop/rearm. Data-ready IRQ stays off. |

## Memory and storage writes

| File and function | Register or operation | Completion assessment |
| --- | --- | --- |
| `dram/a733_dram.c`, `a733_dram_load.c` | NSI port mode/priority/select (`+10,+14,+18`), PMU period/enable/clear (`+c8,+c0,+c4`) | Config fields read back directly (NSI clocks read-only). PMU disables, clears, enables and waits its window (counter-stability check selects disable-before-collect). |
| `storage/a733_mmc_platform.c` (`registers`, `core_sd_module`, `core_sd_signal`, close) | SDC clocks/resets, GIC disable, PIO `0x02000000 +70/+48` PF switch | Waits masked/inactive IRQ and > 10 µs reset hold, requires stopped card clock and `CMD_LOAD` clear before clock changes or close, and polls `+48` until 1.8 V. |
| `storage/sunxi_mmc.c` (`setup`, `sd_clock`, `sd_signal`, `command_step`, DMA, write) | `GCTRL` resets, `CMD` (`CMD_LOAD` bit 31, update bit 21), `RINTSTS`, `STATUS`, `DMAC`/`IDST` | Polls soft/FIFO/DMA resets and `CMD_LOAD` clear (primary tests defer both 125 µs). Enforces rounded-safe CMD0/CMD11/clock holds, DMA teardown before CPU acquire, and CMD24/CMD13 plus readback for updates. |
| `storage/sunxi_sdio.c`, `sdio_card.c`, `a733_storage_update.c` | SMHC reset/clock/FIFO/status, CMD5 OCR, CMD52 readback, single-sector verify | Same SMHC predicates, bounded OCR ready retries, CMD52 readback and owned readback comparison before receipt publication. |

## PCIe and USB writes

| File and function | Register or operation | Completion assessment |
| --- | --- | --- |
| `usb/a733_usb_platform.c`, `a733_usb.c` | USB0 CCU `+1340,+1304,+1300`, SoftConn `0x04100000 +40` | Rounded-safe 10 µs ref, 150 ms detach (after SoftConn clear), 1 ms reset assert and 40 µs release holds. Legacy `a733_usb.c` uses `DSB after` and raw-counter tails. |
| `usb/a733_usb2_platform.c`, `a733_usb3_phy.c` | USB2/DWC3 clocks/globals, Combo0 reset `+0`, PLL req `+c`, PMA ready `+900` | Config readbacks, rounded-safe 1 ms reset/PLL holds, 10 ms fallback wait and 5 ms fallback hold (vendor polls 5 µs). |
| `usb/a733_xhci.c`, `a733_xhci_tinyusb.c` | `USBCMD.HCRST`, `USBSTS.CNR/HCHalted`, `PORTSC.PR/PED`, rings, hub `bPwrOn2PwrGood` | Polls HCRST, CNR, HCHalted and PR clear (deferred in host tests). Requires event-cycle transitions and rounded-safe hub power-good delay before first hub status transfer. |
| `usb/a733_typec.c`, `a733_typec_pd.c` | FUSB302 reset, toggle, comparator, VBUSOK, PD FIFO | Polls reset/toggle, uses 100 µs comparator hold (above 50 µs minimum) and 120 ms debounce, checks VBUSOK clear on discharge, and bounds GoodCRC/VDM/35 ms PS_RDY waits. |

## Native barriers and vendor delays

All native providers below complete stores with `DSB SY` per
[the barrier rules](driver-validation.md).

| Sequence | Native provider and barrier | Source delay and assessment |
| --- | --- | --- |
| CPU park, N, UPDATE, restore | `apps/os/cpu.c:clock_write`, `cpu-opp-step.c:cpu_write` (`DSB after`) | Boot0 20 µs guarded holds after park, N→UPDATE, LOCK and reselect. |
| Thermal setup/flags | `apps/os/thermal.c` via `os_owner_rd/wr/update` (`DSB both`) | No inter-write settle. Conversion readiness separate. |
| PMIC DATA, CNTR, status | `a733_pmic_native.c` (`DSB after` writes, `DSB both` reads) | Manual §18.11.10.4–5. Wire completion via `INT_FLAG`/status. |
| PCK delay row, policy, status | `a733_power_domains_native.c` (`DSB both`) | Hardware delay fields implement sequence. PMIC settles separate. |
| NSI priority and counters | `apps/board-bundles-dram/main.c:bb8_access` (`DSB both`). Counter API currently unbound | No priority field delay. `__nsi_pmu_timer_store_v2:705` uses 10 µs after enable. |
| MMC and SDIO | `a733_mmc_platform_native.c` and `a733_radio_platform_native.c` (`DSB both` + explicit DSB callback) | 10 µs reset hold, five guarded CMD0/UHS holds. Vendor HWRST holds inapplicable. |
| PCIe PERST, speed change, iATU, PM, NVMe | PCIe DSB callbacks and pin provider | Guarded 100 ms PERST holds (`__sunxi_pcie_host_init:697–711`), guarded 10 ms D3hot/D0. CQ phase precedes payload read. |
| USB0 and legacy USB0 | `a733_usb_platform_native.c` (`DSB both`), `a733_usb.c` (`DSB after`) | `sunxi_udc_board.c`: 10 µs ref + 40 µs grouped hold, plus 150 ms detach and 1 ms reset. |
| USB2, Combo0 USB3 PHY, xHCI | `a733_usb2_native.c` (`DSB both` + explicit barrier) | Guarded 1 ms resets, 10 ms/5 ms fallback holds, guarded hub power-good delay. |
| Type-C and PD | `platform/a733/typec_native.c` (`DSB both`) | 100 µs comparator hold, 120 ms debounce, PD protocol timers. |

## Files without independent hardware-completion sites

| Directory | Files and role |
| --- | --- |
| `drivers/clock` | `a733_clock_leases.c` (software leases), `a733_cpu_cycles_native.c` (PMU enable/read with ISB). |
| `drivers/dram` | `a733_dram_copy.S`, `a733_dram_decode.c`. |
| `drivers/power` | `a733_pmic_native.c`, `a733_power_domains_native.c`, `a733_pmic_consumer.c`, `a733_rail_leases.c`, `a733_perf_mode.c`. |
| `drivers/thermal` | `a733_thermal.c` (calibration and policy, no MMIO). |
| `drivers/storage` | `a733_mmc_platform_native.c`, `storage_digest.c`, `storage_update_usb.c`. |
| `drivers/usb` | `a733_usb_platform_native.c`, `a733_usb2_native.c`, `diagnostic.c`, headers and `tusb_config.h`. |
| `drivers/usb/host` | `hid.c`, `serial.c`, `serial-native.c`, `serial-control.inc`, `uvc.c`, `hub.patch`, `superspeed.py`, `serial-source.py`, `cadence-source.py`, `tusb_config.h`. |

## Model evidence and remaining gaps

All cache paths below are relative to `~/.cache/sunstoneos/build/model-fidelity-1031/`.

- **[power-write-order.py](../checks/power-write-order.py).** Exercises PMIC
  DATA/CNTR posted-write DSB completion against a 500 µs bus event, USB minimum
  holds, barrier removal and invalid counters ([evidence](evidence/driver-completion-power.jsonl)).
- **CPU clock, PCK and PMIC.** The CPU clock suite covers delayed `N` and the
  20 µs N-to-UPDATE hold ([CPU clocks](cpu-clock.md)). `checks/power-domains-model.h`
  defers status by `ack_us` and `checks/a733-pmic.c` models timed wire events.
- **PCIe.** 43 deferred-ATU/PHY/link cases pass in `power/pcie-latency-3/`,
  failure cases in `power/pcie-diagnostics/`, PM/NVMe/stuck-ATU1 in
  `power/pcie-pm-hold-2/`, and identical Gen1 write traces (157 root, 43 copy,
  45 64-bit BAR, 6.4–7.5 ms closure runs) in `power/pcie-final/` and
  `power/pcie-final-traces/`.
- **MMC and USB.** Primary MMC defers reset and clock UPDATE (125 µs) with
  missing-wait failures. USB reset/run/port/PMA cases pass in
  `power/usb-latency-final/`, `power/usb0-hold-2/`, `power/usb3-hold-1/` and
  `power/hub-pma-final/`.
- **[power-hold-boundaries.py](../checks/power-hold-boundaries.py).** Exercises
  USB0, USB3 and MMC fractional-counter holds with a 625.023 µs trigger
  callback (`power/hold-boundaries-2/`, `power/pcie-hold-1/`,
  `power/mmc-hold-1/`, `power/mmc-uhs-hold-1/`).

Physical board qualification gaps for clocks, power and thermal protection are
tracked in [power and thermal status](status/power-thermal.md).
