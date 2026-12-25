# Design: MBUS at boot0's 600 MHz in every image, and G2D at the vendor's 300 MHz

Status is **implemented and host-modeled, with EL3 MBUS restoration to 600 MHz qualified on both boards** (verified DRAM pattern preserved, [memory and DMA status](../status/memory-dma.md), [records](../evidence/mbus-restore.jsonl)). Dedicated frozen-bundle comparisons and G2D 300 MHz vs 100 MHz digest comparisons remain open on hardware.

Every image launched after returning to the A733 boot ROM inherits Memory Bus (MBUS) at 400 MHz instead of boot0's vendor rate of 600 MHz (the manual's maximum). MBUS clocks the memory fabric between DRAM and DMA bus masters listed in `MBUS_MAT_CLK_GATING_REG` (manual §4.1.6.83), covering the three `MSI_LITE` bridges, `STORE`, `SERDES`, `VID_IN`, `NPU`, `GPU`, both video engines, `DE`, and both IOMMUs. CPU cores bypass MBUS through the interconnect (`NSI`). Both changes below modify clocks only and change no voltages.

## Why the boot ROM leaves MBUS at 400 MHz

- **boot0 (`829ea8e3`, `0x57a4c`–`0x57b28`).** Sets `MBUS_CLK_REG` (`0x02002588`) to `0x81000000` (gate on, source 1 `PERI0_600M`, divider 1, 600 MHz) after DRAM training.
- **Boot ROM (`a8e31821`, `rom-copy-20261016-084055`).** Every forced-FEL return enters at `0x20`, passes 127 to the FEL dispatcher (`0x22c`), invokes clock setup `0x2444`, and runs MBUS routine `0x2084`–`0x2160` in six steps (gate off with update poll up to 10 ms / 240,000 ticks, assert `MSI_LITE0` MBUS reset bit 17 at `0x02002594`, wait 10 µs and clear divider, wait 10 µs and select source 4 `PERI0_400M`, release reset bit 17, enable gate), leaving `0x84000000` (400 MHz).

## Restoring 600 MHz from SRAM at EL3

`a733_el3_mbus_restore()` ([`include/a733_el3_mbus.h`](../../include/a733_el3_mbus.h)) runs at Exception Level 3 (EL3) in the monitors (`platform/a733/monitor.c`, `apps/storage-read-single-core/monitor.c`) and SMP boot (`apps/os/boot.c`) before security setup or secondary-core release.

- **Admission.** Acts only when `MBUS_CLK_REG` (masked by `0x9f00001f`) equals the ROM's `0x84000000` and `MSI_LITE0_BGR_REG` reads released (`0x00030001`). Already-restored `0x81000000` returns 0 immediately, and unexpected words are left untouched for downstream fabric checks.
- **Idle-master guard.** Before touching MBUS, it verifies that masters an earlier image could leave active are quiet, skipping without writing (codes 8–10, logged by the monitor while continuing at 400 MHz) if any is busy. GPU (`+0xb20` bit 31, `+0xb24` bit 0) and NPU (`+0xb00` bit 31, `+0xb04` bit 0) must be clock-gated (code 8). DMA0 (`+0x704` bits 0 and 16 open) must have `DMA_STA_REG` (`0x04601030`) equal to 0 (code 9). Crypto Engine (`+0xac4` bits 0 and 16 open, left clocked by ROM) must have `CE_TLR_NS`/`CE_TLR_S` (`0x04603010`/`0x04603810`) clear under mask `0x8421` (code 10).
- **SRAM execution window.** Because images execute from DRAM and MBUS is gated with `MSI_LITE0` reset during the switch, `a733_el3_mbus_restore()` copies the 340-byte stackless, position-independent routine [`boot/a733/mbus-window.S`](../../boot/a733/mbus-window.S) (`a733_mbus_window_code[]`) to SRAM A2 at `0x5f000`, invalidates the instruction cache, and executes the ROM's six steps with source 1 (`PERI0_600M`), writing divider before source (manual §4.1.4.3). `checks/sram-window-reservation.py` protects `0x5f000`–`0x5ffff` from colliding with launchers (`0x52000`–`0x55fff`), FEL scratch (`0x71000`), survey (`0x73000`), and ROM stacks (forced-FEL return clears it).
- **Errors and logging.** Update-wait timeouts (steps 1, 3, 4, or 6) release `MSI_LITE0` reset and re-enable the gate from SRAM before returning codes 1–6. Readback mismatch returns 7. Codes 1–7 (`A733_MBUS_FAILED`) halt startup (status 4 in monitors, status 2 detail `0x200 | code` in SMP boot). Returning monitors log `MBUS <before> <after> <code>` on change, skip, or error. Post-return FEL dumps cannot confirm 600 MHz because returning to ROM re-runs the 400 MHz setup.

In OS images, `A733_BOARD_FABRIC` (`include/a733_board.h`) declares `0x81000000` (600 MHz) as the shared fabric constant. Standalone fabric-rewriting helpers (`tools/vendor-mbus.py`) were deleted in December 2026.

## G2D runs at 300 MHz

Following `sun60iw2p1.dtsi` (lines 3383–3384) and `ccu-sun60iw2.c`, `apps/os/g2d.c` programs `A733_G2D_MODULE` to source 0 (`PERI0_300M`, undivided 300 MHz) after verifying `PERI0_2X / 4 == 300 MHz` and software/auto gates for `PERI0_2X`, `PERI0_600M`, and `PERI0_300M` (manual §§4.1.6.249 and 4.1.6.258). Supply stays DCDC2 at 800 mV.

## Deferred changes

- **Video encoder at 624 MHz.** The video decoder cold-starts `PLL_VE0` ([video PLL design](video-pll.md)). The video encoder still needs cold-start PLL configuration to move up to 624 MHz.
- **SDIO Wi-Fi.** Previously deferred here, 200 MHz SDR104 with CMD19 tuning on SMHC1 is now board-qualified ([radio status](../status/radio.md)).

## Budgets, checks, and open work

At AArch64 `-O2`, the restore uses 352 bytes of text (512-byte budget) plus 340 bytes of window data (512-byte budget), taking 30 µs in the modeled 400-to-600 MHz switch (100 µs budget) and a single register read when already at 600 MHz.

- `checks/el3-mbus.py OUTPUT` runs sanitizer checks on admission, master guards, and readback, verifies `mbus-window.S` assembly matches `a733_mbus_window_code[]` with zero relocations, runs the window at `0x5f000` under Unicorn (including timeout at each wait), and pins the 16 cited ROM/boot0 words.
- `checks/a733-monitor-are.py` verifies the six MBUS writes precede BL31 security setup and checks codes 0, 8, and 9 in monitor logs.
- `checks/sram-window-reservation.py` rejects any SRAM overlap with `0x5f000`–`0x5ffff`.

Open board work includes measuring ShuffleNetV2 at 492 and 852 MHz under 600 MHz MBUS, comparing G2D digests at 300 MHz against 100 MHz, and adding encoder PLL cold start.
