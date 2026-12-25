# Clock audit of SunstoneOS rates against vendor top points and A733 limits

SunstoneOS defaults every hardware block to the highest vendor operating point
for the chip's speed bin, with the vendor's supply voltage
([AGENTS.md](../AGENTS.md)). An *operating point* pairs a clock rate with a
supply voltage from the vendor device-tree tables. The *speed bin* comes from
Security ID (SID) eFuse word `0x0300624c` (bits 23:16 if nonzero, else bits
15:8). Both development boards read code `4`, column `vf0400` (`0x496` on port
3-3, `0x495` on port 3-1). The board crystal oscillator (DCXO) runs at 26 MHz,
so the CPU tables' `26m` columns apply, and `PLL_REF` divides it to the 24 MHz
reference used by peripheral PLLs ([provider-clock-reference.md](provider-clock-reference.md)).

## Current SunstoneOS rates against vendor top and hardware limits

Rates are in MHz unless noted. Subsystem evidence lives in the linked status
files and `docs/evidence/`.

| Block | Current SunstoneOS | Vendor top (`vf0400`) | A733 hardware limit | Gap and status |
| --- | --- | --- | --- | --- |
| CPU-L (6 × A55) | 1794 at 1000 mV (OS boot switch) | 1794 at 1000 mV (`vf.dtsi:599`) | 2000 (DS:1059) | None (board-demonstrated, [power-thermal](status/power-thermal.md)) |
| CPU-B (2 × A76) | 2002 at 1050 mV (OS boot switch) | 2002 at 1050 mV (`vf.dtsi:1340`) | 2000 (PLL VCO to 2.26 GHz, UM 5.1.10) | None (board-demonstrated, [power-thermal](status/power-thermal.md)) |
| DSU (L3 cache) | 1274 at 1000 mV (OS boot switch) | 1274 at 1000 mV (`vf.dtsi:1989`) | Unstated | None (board-demonstrated. Shipped Orange Pi kernel omits dsufreq and stays at 494) |
| GPU | 1008 at 960 mV | 1008 at 960 mV (`vfdefault`, `dtsi:4736`) | Unstated (1.8 GHz typical VCO) | None (board-demonstrated, [GPU](status/gpu.md)) |
| NPU | 852 at 800 mV default | 852 at 800 mV (`vf.dtsi:2069`) | Unstated (other bins to 1188) | None for bin 4 (board-demonstrated, [NPU](status/npu.md)) |
| Video VE0 / VE1 | 624 at 800 mV cold start | 624 at 800 mV (`vf.dtsi:2169`) | Unstated (1.872 GHz typical VCO) | None (both board-demonstrated, [video](status/video.md)) |
| ISP and CSI | 324 each (`PLL_VIDEO0` 4X) | 324 on board (`dts:3626`) | SoC tree lists 600 / 540 | None for this board |
| Display engine | 600 (`PLL_DE` 3X) | 600 (`dts:2715`) | 696 for 4K (UM 4.1.4.3) | None at vendor rate (modes above 1080p unimplemented) |
| G2D / Deinterlacer | 300 (`PERI0_300M` / `PERI0_600M ÷ 2`) | 300 (`dtsi:3364`, `3383`) | DI301 up to 500–550 (DS:1299) | None against vendor |
| DRAM (LPDDR5) | 2040, P-state 0 (12 GiB) | 2040 for strap 5 | 2400 LPDDR5 (DS:1091) | None against vendor, 15% below SoC max ([DRAM](#dram-runs-the-only-set-that-boot0-holds-for-this-boards-strap)) |
| MBUS / NSI / AHB | 600 / 600 / 200 (`A733_BOARD_FABRIC`) | 600 / 600 / 200 | 600 / 700 / 200 (UM 4.1.4.3) | None (EL3 restores MBUS 600 after ROM return) |
| microSD (SMHC0) | 200 SDR104 at 1.8 V (150 fallback) | 150 SDR104 (`dts:1637`) | 200 SDR at 1.8 V (DS:1108) | None (board-qualified on both ports, [storage](status/storage.md)) |
| SDIO Wi-Fi (SMHC1) | 200 SDR104 after CMD19 tuning | Up to 208 (`dts:1663`) | 200 SDR at 1.8 V (DS:1108) | None (board-qualified, [radio](status/radio.md)) |
| Crypto engine | 400 (`PERI0_400M`) | 400 (`dtsi:2408`) | Unstated | None |
| Bluetooth UART1 | 3.125 Mbaud default | 1.5–3.125 Mbaud | 10 Mb/s at 160 MHz APB (DS:1704) | None (board-qualified, [radio](status/radio.md)) |
| S_TWI0 (PMIC) | 400 kHz inherited (`0x28`) | 400 kHz (`dts:1946`) | 400 kHz fast mode | None (board-demonstrated) |
| SPI | Up to 24 (`SYS24M`) | 100 (`dtsi:3585`) | 100 (DS:1743) | Up to 4× below max (no current peripheral needs more) |
| PCIe | Gen3 target (8 GT/s) | Gen3 (`dtsi:5079`) | Gen3 (DS:1661) | Host checks only (no physical endpoint attached) |
| USB2 / USB3 PHY | `SYS24M`, pipe 120 / raw DCXO | Same | Protocol rates | None |
| I2S0 | 24.576 (`AUDIO1` DIV5) or 22.5792 (`AUDIO0`) | Same | Audio rates | Header clock timing awaits external measurement |
| GPADC / THS / Timer | 24 (`SYS24M`) / 24 (`CNTFRQ_EL0`) | 24 / 24 | 1 MHz ADC sampling | None |

Core PLLs observed on both boards are `DCXO` 26 MHz (`0x07090160 = 0x983fb0f7`),
`PLL_REF` 24 MHz (`0xf8675f00`, N = 96, M = 104), `PLL_PERI0` 2400 MHz VCO
(`0xff126310`, giving 1200, 800, 600, 480, 400, 300, 200, and 150 MHz outputs),
and `GIC` 100 MHz (`0x84000003`). `SMHC2` (eMMC) is unused because neither
board has populated eMMC.

## Pinned reference sources

Board kernel files come from `orangepi-xunlong/linux-orangepi` at
`2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`.

| Short name | File | SHA-256 |
| --- | --- | --- |
| `vf.dtsi` | `sun60iw2p1-cpu-vf.dtsi` V0.9 (CPU, DSU, NPU, VE tables) | `d5535630…` |
| `dtsi` / `dts` | `sun60iw2p1.dtsi` / `sun60i-a733-orangepi-zero3w.dts` | `1c7313f6…` / `31145367…` |
| `ccu.c` | `ccu-sun60iw2.c` | `1d32bb85…` |
| DS / UM | A733 Datasheet V0.93 / User Manual V1.00 | `ebbdf6a9…` / `cdd77e57…` |
| `boot0` | `boot0_sdcard_orangepizero3w.fex` and 1800M variant | `829ea8e3…`, `d2a9bccc…` |
| `sys_config` / Schematic | `sys_config.fex` (`a95129bf`) / Schematic v1.2 | `eb598823…` / `4e0e92af…` |

## DRAM runs the only set that boot0 holds for this board's strap

Schematic sheet 7 draws one 32-bit LPDDR5 package without a part number, and
LPDDR5 mode registers MR5–MR8 are not logged by boot0, so the fitted part's
speed grade is unconfirmed. The A733 datasheet caps LPDDR5 at 2400 MHz
(4800 MT/s inferred, 19.2 GB/s on 32 bits) and boot0 trains four P-states at
2040, 1165, 816, and 408 MHz with `DRAM_VCC` 560 mV and 12,288 MiB
(`~/.cache/sunstoneos/evidence/ddr-20261015-223537/firmware.log`).

During training, boot0 reads GPADC channel 1 and `PH16` (`select_mode = 3`) and
indexes `DRAM.ext` at boot0 offset `0x374` (15 slots of 128 bytes). Both boards
select slot 4 (set 5, `para1 = 0xa11a`, `dram_tpr13 = 0x10065`).

| boot0 | Slot (set) | Clock (MHz) | `para1` | Notes |
| --- | --- | --- | --- | --- |
| Default | 0 (set 1) | 2400 | `0xa10a` | Different geometry, `mr17`, `tpr0`, `tpr2`, and `tpr10` |
| Default | 1 (set 2) | 2040 | `0xa10a` | Different `para1` and `tpr13` |
| Default | 4 (set 5, selected) | 2040 | `0xa11a` | Active set on both boards |
| 1800M | 0–2 (sets 1–3) | 1800 | `0xa10a` / `0xa11a` | Slot 4 is empty |

No vendor-validated 2400 MHz parameter set exists for strap 5 and geometry
`0xa11a`. Raising DRAM above 2040 MHz requires identifying the fitted part,
deriving timing words, and qualifying training on both boards.

## The boot ROM sets MBUS to 400 MHz on every return

MBUS (`CCU+0x588`, UM 4.1.6.76) clocks the memory fabric for DMA, storage,
SERDES, camera, NPU, GPU, video, display, and IOMMU masters. While boot0 leaves
MBUS at 600 MHz (`0x81000000`, `PERI0_600M`), every return to forced FEL entry
(`0x20`) runs the boot ROM (`a8e31821`) clock setup at `0x2084`, which switches
MBUS to 400 MHz (`0x84000000`, `PERI0_400M`).

Every EL3 entry in SunstoneOS restores `0x81000000` (600 MHz) using
`include/a733_el3_mbus.h` before security setup ([design](designs/mbus-restore.md)),
and `A733_BOARD_FABRIC` (`include/a733_board.h`) holds that 600 MHz word shared
for all bus clients.

<a id="microsd-defaults-to-400-khz-and-sdr104-at-150-mhz-has-not-run"></a>

## microSD and SDIO reach 200 MHz SDR104

The earlier 400 kHz microSD and 25 MHz SDIO limits are resolved. The OS SD
owner (`SMHC0`, `PF0`–`PF5`, card detect `PF6`, `DC1SW2` 3.3 V VDD, `CLDO5`
1.8 V `VCC18-PF`) now defaults to 200 MHz SDR104 with a 150 MHz fallback on
narrow tuning windows and is board-qualified for reads and FAT32 writes on both
ports ([storage status](status/storage.md)). The Wi-Fi SDIO host (`SMHC1`) is
board-qualified at 200 MHz SDR104 after CMD19 tuning ([radio status](status/radio.md)).

## A read-only dump measures the clock tree

The FEL read-only dump `clock-audit-words` (`tools/board-bundles-next-read.py`,
frozen under `~/.cache/sunstoneos/evidence/board-bundles-20261025-clock-audit-2/`)
reads 380 words without writing device registers, covering the SID speed-bin word, 299
CCU registers (`0x02002000`–`0x02003f50`), 34 PRCM registers below
`0x07010340`, 41 CPU PLL registers below `0x08873034`, and five RTC clock words
(`0x07090000`–`0x0709016c`) when gated open. Because returning to FEL resets
MBUS to 400 MHz, live restored rates are recorded by images before return.

## Ranked changes

All major clock gaps from the initial audit (MBUS 600 MHz, CPU-L/CPU-B/DSU top
points, NPU 852 MHz, G2D 300 MHz, VE0/VE1 624 MHz, microSD and SDIO 200 MHz
SDR104) are implemented and board-demonstrated. Remaining open items are listed
below.

1. **DRAM 2400 MHz.** Deferred until the LPDDR5 package marking or MR5–MR8
   identifies the part's rating and a strap-5 parameter set is qualified.
2. **SPI 100 MHz.** Deferred until a board SPI peripheral needs more than the
   current 24 MHz `SYS24M` module clock.
3. **Display modes above 1080p and audio header timing.** 4K display modes (696
   MHz DE) are unimplemented, and both I2S clock families await external pin
   measurements.
4. **Unread boot0 clock defaults.** Tabulate `APB0`, `APB1`, `PLL_DDR`,
   `PLL_PERI1`, and `PLL_VIDEO0`–`2` from the port 3-3 dump record.
