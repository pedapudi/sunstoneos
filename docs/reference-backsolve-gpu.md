# GPU reference sequence and historical integration comparison

The current A733 GPU power path selects the vendor's 1008 MHz at 960 mV
operating point. [The power controller](../drivers/gpu/a733_gpu_power.c)
enables `PLL_GPU0`, releases bus reset, opens the bus and core clocks, and
waits for `CORE6` to reach `ON`, while
[the supply provider](../drivers/gpu/a733_gpu_platform.c) raises DCDC4 to
960 mV beforehand. The current [compute queue](../platform/a733/gpu_queue.c)
maps workload pages at most 256 KiB ([the VM planner](../drivers/gpu/pvr_gpu_vm.c)
rejects larger pages) and implements executed-command health checks, vendor
secure writes, initial timer correlation, and startup MMU-cache invalidation.
See [GPU status](status/gpu.md) for current board capabilities and open work.

This document records the vendor cold-boot-to-firmware-start reference sequence
derived from the Allwinner A733 Driver Development Kit (DDK), Linux BSP, and
pinned boot binaries, followed by the historical October 31 source comparison
against early native commit `9b0c7039` (archived under
`~/.cache/sunstoneos/evidence/ref-gpu-hang-1031/`). In the historical audit
sections below, **Observed** marks direct source behavior or recorded
measurements, **Inferred** marks a predicted consequence, and **Unknown** marks
a question not settled by the cited source.

## Terms

- **TOP5 and CORE6.** The GPU's two power domains in the PCK-600 power
  controller at `0x07060000`, specifically domain 5 (GPU top, `0x07065000`) and
  domain 6 (GPU core, `0x07066000`). Each row is an Arm Power Policy Unit (PPU,
  Arm DEN0051E) with a policy word at `+0x0`, a status word at `+0x8` (`8`
  means `ON`), and a Power Control Register (`PWCR`) at `+0x20` enabling device
  handshakes.
- **Q-Channel.** The Arm low-power handshake between a PPU and the hardware
  block in its power domain.
- **GPU wrapper.** Allwinner wrapper registers at `0x01880000` inside the
  `0x01800000`–`0x0188ffff` GPU aperture holding DVFS, interrupt, DRAM
  security (`drm_ctrl`), and Q-Channel override words (`sunxi_dvfs_ctrl.c:113–150`).
- **SMC0.** The DRAM security firewall at `0x0a000000` (address given in the
  A733 manual, register names taken from vendor code).
- **SPC.** The Secure Peripheral Controller at `0x02054000`, which grants or
  restricts Non-Secure bus access per peripheral port (known only from BL31's
  writes).
- **SLC.** The 16 KiB PowerVR System-Level Cache. CPU cache maintenance alone
  does not flush or invalidate lines held in the GPU SLC.
- **Stall.** A bus access that fails to complete. Independent watchdog recovery
  is documented in [watchdog.md](watchdog.md).

## References and their gaps

Source manifests live in
`~/.cache/sunstoneos/evidence/reference-backsolve-20261025/gpu/sources.json`
and `~/.cache/sunstoneos/evidence/gpu-wrapper-reference-20261025/sources.json`.
Kernel and BSP files come from `orangepi-xunlong/linux-orangepi` at
`2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f` (Linux 6.6.98), and boot binaries
and configs come from `orangepi-xunlong/orangepi-build` at
`a95129bf30ea11886cc35f08ebb3e69695a26656`.

| Short name | File |
| --- | --- |
| `sunxi_platform.c` | BXM DDK `services/system/rogue/rgx_sunxi/sunxi_platform.c` |
| `pck600_domains.c` | BSP `drivers/pm_domain/pck600_domains.c` |
| `ccu-sun60iw2.c`, `ccu_nm.c`, `ccu_gate.c`, `ccu_common.c` | BSP `drivers/clk/sunxi-ng/` |
| `sun60iw2p1.dtsi`, board dts | `arch/arm64/boot/dts/allwinner/sun60iw2p1.dtsi`, `sun60i-a733-orangepi-zero3w.dts` |
| kernel config | `external/config/kernel/linux-sun60iw2-current-a733.config` |
| manual | A733 User Manual V1.00 |
| `boot0` | `boot0_sdcard_orangepizero3w.fex`, SHA-256 `829ea8e3…07fabe3`, loaded at `0x47000` (file offsets) |
| `BL31` | `monitor.fex`, SHA-256 `8af16b86…5b2632`, TF-A v2.5 debug build `7dddb263a-dirty`, loaded at `0x48000000` (file offsets) |
| `SCP` | `scp.fex`, SHA-256 `07e6b976…b42749`, RISC-V management firmware (file offsets) |

The active vendor Linux drivers are `pck600_domains.c` (`CONFIG_AW_PCK600_DOMAINS=y`,
not `gpu_domain.c` or `pm_domains.c`), `ccu-sun60iw2.c`, `axp2101-regulator.c`,
`sunxi-nsi.c`, and `sunxi-smc.c`. Unavailable inputs in the pinned vendor drop
are the source code for `boot0`, `BL31`, and `SCP`, SPC and SMC0 register
manuals, the proprietary DDK firmware `rgx.fw` (SunstoneOS uses Imagination's
open firmware `rogue_36.56.104.183_v1.fw`, SHA-256 `1db1c399…f9c0d2`), and the
meaning of reserved `PLL_GPU0` bit 24 set by `boot0`.

## The vendor sequence from cold boot to firmware start

The vendor boot chain runs `boot0`, `BL31`, `SCP`, and Linux. SunstoneOS boots
from ROM FEL (or microSD), calls `boot0` DDR/PMIC/clock routines via
[boot/a733/ddr-entry.S](../boot/a733/ddr-entry.S), and runs its own EL3 setup
(`a733_el3_security_setup()` in [apps/os/boot.c](../apps/os/boot.c)) before
entering Non-Secure EL1.

### 1. boot0 sets no GPU state beyond a DCDC4 enable and one PLL bit

`boot0` never touches PCK-600, the GPU register window, SMC0, `R_CCU + 0x1ac`,
GPU clocks `0xb20`/`0xb24`, or DCDC4 voltage bits. In its PMIC and clock
routine (`0x1fac`), it reads chip version `0x03000024`, sets AXP8191 DCDC4
enable bit 3 (`0x10`) plus bit 7 of `0x13`–`0x1a` (outside the 7-bit voltage
selector), and sets reserved bit 24 on thirteen PLL registers including
`PLL_GPU0` (`0x020020e0`, producing `0x41104500` instead of manual reset
`0x40104500`) while leaving `PLL_GPU0` disabled. DRAM init (`0x2bdc`) sets
`R_CCU 0x07010250` bit 0 twice and configures NSI words without touching SMC0.

### 2. BL31 makes peripherals and clock registers non-secure

On cold boot and resume, BL31's `sunxi_security_setup` (`0xc3b8`) opens
Non-Secure access across SPC ports 0–13 and 16–23 (`0xffffffff`), SPC port 14
(`0x020540e0 = 0xfffffbff`, keeping bit 10 and port 15 untouched), `R_TZMA`
(`0x07003000`, `+0x4`, `+0x8 = 0`), `R_SPC` (`0x07002004`, `+0x14`, `+0x24 =
0xffffffff`), `R_PRCM 0x07010290 |= 7`, `CCMU_SEC_SWITCH_REG 0x02003f00 = 7`
(manual 4.1.6.278, making `PLL_GPU0_CTRL_REG` Non-Secure), and `DMA0`/`DMA1`
security words (`0x04601020`, `0x04024020 = 0xffff`). BL31 never touches the
GPU register aperture, PCK-600, GPU clocks, NSI, or SMC0 `0x0a0000b0`.

### 3. The SCP firmware touches GPU state only on resume from suspend

U-Boot launches `SCP` via SMC `0x8000ff10` (`arch/arm/lib/bootm.c:407–412`).
Cold start executes no GPU, PCK, PLL, or DCDC4 code. Only the system-suspend
resume handler (`0x55a0`) sets PCK policies 0–10 to `8`, restores 14 saved PLL
registers (including `PLL_GPU0`), clears bits 3 and 8 of `R_CCU 0x07010250`,
and restores eight generic SMC0 regions. U-Boot itself writes no GPU, PCK,
SMC0, or DCDC4 voltage registers.

### 4. The kernel brings up shared resources before the GPU module loads

1. **Critical GPU bus gates.** `ccu-sun60iw2.c` marks the GPU AHB gate
   (`0x020025c0` bit 7) and MBUS gate (`0x020025e0` bit 16) as
   `CLK_IS_CRITICAL` and `PLL_GPU0` as `CLK_IGNORE_UNUSED`.
2. **PCK-600 domains.** `pck600_domains.c` enables `R_CCU + 0x1ac` and adopts
   active domains (`TOP5` reads policy 8, status 8 from reset) without
   registering `CORE6` (commented out in `sun60iw2p1.dtsi:769–773`). Later
   `TOP5` power-ons write policy 8, execute `DSB SY`, and poll status for up to
   10 ms.
3. **NSI.** `sunxi-nsi.c` attaches GPU master 6 to `TOP5` without programming
   bandwidth limits on A733.
4. **DCDC4.** The board device tree marks DCDC4 always-on (`500–1540 mV`,
   10 mV steps in register `0x15`, ramp `250 µV/µs`) as `gpu-supply`.

### 5. The GPU probe powers, clocks and raises the voltage before the identity read

`pvrsrvkm.ko` (`PVR_SYSTEM=rgx_sunxi`, `SUPPORT_LINUX_DVFS`) runs
`sunxi_platform_init` (`sysconfig.c:281`) in seven steps.

1. **Operating point.** `sunxi_get_opp` picks 1008 MHz (`opp@1008000000`) and
   `opp-microvolt-vfdefault` = 960 mV (because `vf_mapping_table` is absent in
   the kernel DTS, and U-Boot codes 0–2 also map to 960 mV).
2. **Supply.** Write DCDC4 selector `0x2e` (960 mV), wait 1 ms ramp delay plus
   200 µs (`sunxiSetVoltage`).
3. **`TOP5`.** Runtime PM get (already `ON` at cold boot).
4. **`CORE6`.** Write `0x07066020` (`PWCR`) = 0 and `0x07066000` (policy) = 8.
5. **Clocks and reset (`sunxi_enable_clks_wrap`).** Enable `PLL_GPU0` at its
   inherited 840 MHz factors (`N = 70`, `P0 = 2`, three consecutive lock reads
   at 3 µs spacing), enable `PERI0` outputs, release GPU reset (`0x02002b24`
   bit 16), open GPU bus gate (`0x02002b24` bit 0), open core clock gate
   (`0x02002b20` bit 31 with update bit 27), and re-trigger update bit 27.
6. **Rate (`sunxiSetFrequency(1008 MHz)`).** Reprogram `PLL_GPU0` to `N = 84`,
   `P0 = 2` (2016 MHz VCO, 1008 MHz output, keeping `boot0`'s bit 24 for
   `0xe9105300`), wait for lock, and reopen the output gate.
7. **Identity read.** Read `RGX_CR_CORE_ID__PBVNC` via two 32-bit loads
   (`0x01800024` then `0x01800020`), followed by `RGX_CR_MULTICORE_SYSTEM` and
   SLC size.

### 6. Firmware start follows the secure configuration

Before `RGXStart`, the driver records an initial `RGX_CR_TIMER` (`0x01800160`)
correlation and calls `sunxi_secure_config` (`sunxi_platform.c:964–979`),
writing `2` to SMC0 `0x0a0000b0` and `0` to wrapper `drm_ctrl` `0x01880014`.
`RGXStart` then clears `RGX_CR_SYS_BUS_SECURE` (`0x0180a100`), runs the soft
reset sequence, initializes SLC, MIPS wrapper, and AXI-ACE, configures MIPS
boot/data/exception remaps plus BRN 63553 address-zero remap (skipping BIF
init on MIPS), and releases the MIPS GARTEN reset.

## Historical October 31 audit (resolved in current OS code)

The table below preserves the October 31 comparison between frozen early
native commit `9b0c7039` (`ladder-wdt3/2-firmware`, which stopped in `compat()`
at `platform/a733/gpu_backend.c:375` with value `0x04040201`, archived under
`~/.cache/sunstoneos/evidence/dev-runs-1031/3-1-gpu-return-204909/`) and
upstream Linux Imagination driver `cbbddb6b08cc9900a87cccaa9b22bbe06aa4f50a`.
Every startup and paging gap listed here has since been implemented in the
current OS GPU backend and compute queue.

| Boundary | Gap in frozen `9b0c7039` | Current OS resolution |
| --- | --- | --- |
| Health completion | Required a KCCB return word of 1 instead of executed-command count | `gpu_backend.c` binds `executed` (OS data +568) and `pvr_gpu_control_count_executed` |
| Vendor secure writes | Omitted `0x0a0000b0 = 2` and `0x01880014 = 0` | `gpu_backend.c:secure_configuration` writes and reads back both words inside `publish` |
| Initial timer correlation | Omitted pre-boot `RGX_CR_TIMER` correlation | `gpu_backend.c:timer_correlation` publishes initial correlation inside `publish` |
| MMU-cache invalidation | Omitted `MMUCACHE` (102) before first workload | `pvr_gpu_service.c` runs `flush_step` before `READY` (`config.flush_mmu = 1`) |
| SLC ownership | Left SLC coherence untested on shared buffers | Board-verified in [gpu-slc-coherence.md](designs/gpu-slc-coherence.md) |
| Workload page sizes | Used 2 MiB pages despite silicon erratum BRN 71317 | `pvr_gpu_vm.c` caps workload pages at 256 KiB |
| Register access | Used 64-bit MMIO loads/stores | `gpu_backend.c` splits every 64-bit GPU register access into two 32-bit transactions |
| Close and recovery | Omitted context cleanup and unacknowledged reset path | `pvr_gpu_service.c` implements context `CLEANUP` and unacknowledged reset recovery |

Firmware errata metadata (`BRN 63553`, `BRN 71317`, `BRN 44079`) is archived
in [gpu-firmware-container.json](vendor-firmware/data/gpu-firmware-container.json).
Current board qualification status and open hardware items live in
[GPU status](status/gpu.md).
