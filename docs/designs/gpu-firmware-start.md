# Starting the GPU firmware from the open-source host driver

This startup sequence is **board-demonstrated** across the integrated OS GPU service (`platform/a733/gpu_backend.c`, `drivers/gpu/pvr_gpu_start.c`) and the earlier standalone bring-up images (port 3-1 and port 3-3).

Once the GPU powers on in the vendor clock, voltage, and security state (`CORE6` status `8`, identity `36.56.104.183` readable, see [default GPU power path](gpu-vendor-default.md)), the host driver must prepare firmware memory, configure timer correlation and secure wrapper registers, reset the GPU blocks in order, and release the internal MIPS firmware processor. This document derives that sequence from the vendor host driver and compares it against SunstoneOS's [startup controller](../gpu-start.md).

Every step is derived from open-source host driver code and headers in the Imagination Driver Development Kit (DDK) shipped in Orange Pi `linux-orangepi` revision `2ac08e8c`, including the `rgx_sunxi/` platform glue, `binary_sunxi_linux_nulldrmws_release/config_kernel.h`, and `services/server/include/osfunc.h` (cached in `~/.cache/sunstoneos/sources/gpu-fw-start-ddk-2ac08e8c/manifest.json`, paths below relative to `rogue_km/`). The firmware binary itself is never disassembled (`LICENSE.powervr` line 14), and only the container fields parsed by the host driver are used.

The vendor kernel driver (DDK 24.2, `include/pvrversion.h:47–48`) requests its own unpublished `rgx.fw.36.56.104.183` (`rgxinit.c:1892–1944`) and rejects any container version other than 24.2 (`rgxfwimageutils.c:828–844`). SunstoneOS runs Imagination's open-driver firmware `rogue_36.56.104.183_v1.fw` (version 1.1, container header version 3, open-source flag set, [gpu-firmware-container.json](../vendor-firmware/data/gpu-firmware-container.json)), whose shared-memory layouts match upstream Linux `drm/imagination`. SunstoneOS therefore adopts the vendor's hardware register sequence and platform steps while keeping upstream Linux's firmware structure offsets.

## The vendor's sequence

### Firmware image and memory

- The firmware file consists of an ELF32 MIPS image followed by a 4,096-byte `RGX_FW_INFO_HEADER` and layout table (`services/include/rgx_fw_info.h`), located at `file_size - 4096` (`rgxfwimageutils.c:880–983`).
- Only `PT_LOAD` segments are staged into the code and data allocations matching each segment's virtual address, with any bytes between `filesz` and `memsz` zeroed (`rgxfwimageutils.c:102–169, 679–736, 1089–1131`). MIPS firmware has no coremem sections.
- Boot data (`RGXMIPSFW_BOOT_DATA`, `include/rgx_mips.h:265–274`) supplies the firmware stack, register bank, and MIPS page-table addresses (`rgxfwimageutils.c:1108–1130`, `rgxsrvinit.c:746–812`).
- The firmware heap is a contiguous GPU-virtual region whose low 32 bits form MIPS virtual addresses (`rgxfwutils.c:692`), translated by a 4-byte-per-4-KiB-page table (`include/rgx_mips.h:68, 92–132`, `rgxmipsmmuinit.c:216, 675–680`). Fixed MIPS wrapper remaps place boot code at `0xBFC00000`, boot data at `0xBFC01000`, and exception vectors at `0x9FC02000` (`include/rgx_mips.h:211–233`).
- On a MIPS firmware core, startup writes no GPU Bus Interface (BIF) registers (`rgxstartstop.c:643–657`).

### Shared structures and the core clock

- The host initializes the OS-init, system-init, and connection-control records in firmware memory (`RGXSetupFwOsData`, `rgxfwutils.c:2524–2705`, `RGXSetupFwSysData`, `rgxfwutils.c:1750–2496`), clearing `bFirmwareStarted` and setting the startup marker to `1` (`rgxfwutils.c:2322–2323`).
- The GPU core clock rate is written in three places, namely system-init initial clock (`rgxfwutils.c:2334`), runtime configuration clock (`rgxfwutils.c:2341`), and every timer-correlation record. The vendor reads `clk_get_rate(clk_core)` (`rgx_sunxi/sysconfig.c:313`) after `sunxi_platform_init` sets the top operating point (`sunxi_platform.c:754–760, 922`), which firmware uses to compute timer ticks (`include/rogue/rgx_fwif_km.h:1340`).

### Register access width

Every 64-bit register access in the vendor start calls `RGXWriteReg64` and `RGXReadReg64` (`rgxlayer_impl_common.c:210–285`), implemented as pairs of 32-bit memory-mapped I/O (MMIO) transactions (`osfunc.h:1086–1107`). A 64-bit write stores the low 32-bit word first and the high word second, while a 64-bit read loads the high word (`+4`) and low word (`+0`). No vendor path issues a single 64-bit load or store to the GPU register window.

### The start, in the order the power framework runs it

After `sunxiPrePowerState` opens GPU clocks and `TOP5` (`sunxi_platform.c:342–351`), `RGXPostPowerState` (`rgxpower.c:1010`) executes four stages.

1. **Timer correlation (`rgxpower.c:1030`, `RGXTimeCorrBegin`, `rgxtimecorr.c:271–343, 662–679`).** Reads 64-bit `RGX_CR_TIMER` (`0x160`), retrying if bit 63 differs from bit 31 (a torn 32-bit counter rollover), and keeps bits 47:0 (`rgxfwutils.h:347–363`). Pairs that with OS nanoseconds to write a 40-byte record `{OS ns, 0, CR ticks, K, clock Hz, 0}` into slot `(sequence + 1) mod 256` of the utilization buffer, issues a barrier, and publishes the new sequence count. The scale constant `K = (256 × 10⁶ << 20) / clock_kHz` (`rgxtimecorr.h:77–82, 105–119`) equals `266,305,015` at `1,008 MHz`.
2. **Secure configuration (`RGXDoStart`, `rgxpower.c:865–889`).** Without `SUPPORT_TRUSTED_DEVICE`, calls `sunxi_secure_config` (`sysconfig.c:371`, `sunxi_platform.c:958–979`), writing `2` to `SMC0 +0xb0` (`0x0A0000B0`, `SMC_DRM_GPU_HW_RST`) and `0` to wrapper `GPU_DRM_CTRL` (`0x01880014`) on every power-on before any GPU register write, without readback and without restoring either register on power-off.
3. **`RGXStart` (`rgxstartstop.c`, register offsets from `rgx_cr_defs_km.h`).**
   1. Writes `0` to `SYS_BUS_SECURE` (`0xA100`) and reads it back (`855–860`).
   2. Writes `SOFT_RESET` (`0x100`, 64-bit) with the full mask, then releases Rascal and Dust blocks, then holds only GARTEN, reading back after each (`RGXResetSequence`, `775–816`). Never writes `SOFT_RESET2` (`0x108`).
   3. Reads and updates system-level cache (SLC) control `SLC_CTRL_MISC` (`0x3800`) with hash and burst-combiner bypass (`562–590`).
   4. Performs the 11 MIPS wrapper writes for register base, three boot remaps, the BRN 63553 address-zero remap, address limit, and debug control (`287–456`).
   5. Configures `AXI_ACE_LITE_CONFIGURATION` (`0x38C0`, `710–772`).
   6. Waits `3 µs`, clears `SOFT_RESET` to `0`, reads it back, and waits `3 µs` (`DeassertMetaReset`, `819–829`).
4. **Firmware readiness wait (`rgxpower.c:1039–1052`).** Executes a barrier and polls 32-bit `bFirmwareStarted` for `1` (invalidating cache before each read) every `50 µs` up to `MAX_HW_TIME_US = 500,000 µs` (`sysinfo.h:48, 51`, `pvrsrv.c:3240–3241`).

The vendor powers the GPU off only after firmware acknowledges forced-idle and power-off requests (`RGXPrePowerState`, `rgxpower.c:220, 358`) and `RGXStop` completes (`rgxpower.c:188`).

## SMC0 +0xb0 is written 2 and left there

Reading `SMC0 0x0a0000b0` returns `0` both before and immediately after writing `2`, which matches a self-clearing reset control bit (`SMC_DRM_GPU_HW_RST`) written on every power-on and never restored. Wrapper `drm_ctrl` (`0x01880014`) bit 0 is `drm_bypass` (`sunxi_dvfs_ctrl.c:76–84`), which reads `1` at entry and clears to `0` on write. SunstoneOS writes `2` to `SMC0 +0xb0` and `0` to `drm_ctrl` before the first GPU register write inside `gpu_backend.c:publish()`, recording readbacks for diagnostics without requiring a specific value from `SMC0`.

## What SunstoneOS changes for the vendor start

SunstoneOS's startup (`drivers/gpu/pvr_gpu_start.c`, `platform/a733/gpu_backend.c`) adapts upstream Linux's open-firmware layout while adopting the vendor's six hardware choices.

| Item | Vendor DDK | SunstoneOS A733 start |
| --- | --- | --- |
| Secure configuration | `SMC0 +0xb0 <- 2`, `drm_ctrl <- 0` before `RGXStart` on every power-on, never restored | Performed in `gpu_backend.c:publish()` before the controller's first GPU register step |
| Core clock to firmware | `clk_get_rate` at the configured operating point | `A733_GPU_CORE_HZ` (`1,008 MHz`, or selected performance rate) in system-init and runtime configuration |
| Timer-correlation record | `RGX_CR_TIMER` read and record written before start | Same 40-byte record written to slot 1 with sequence 1 in `gpu_backend.c:timer_correlation()` |
| Started wait | 32-bit word equal to `1` (`0.5 s` timeout) | 32-bit word (`a733_gpu_memory_started`), bounded by the service OPEN deadline |
| `SOFT_RESET2` (`0x108`) | Never written | Omitted from `pvr_gpu_start.c` (29 steps total for pinned firmware) |
| 64-bit register access | Two 32-bit accesses (low word written first, high word read first) | Identical split 32-bit accesses in `gpu_backend.c:raw_read()` and `raw_write()` |

Omitting `SOFT_RESET2` removes six register accesses that upstream Linux emits at the three reset stages and that could stall hardware irrecoverably on the A733. Firmware heap geometry, shared-structure layouts, and the 16 KiB MIPS page table remain upstream Linux's because the open firmware binary is compiled for them. In the current OS build (`platform/a733/gpu_reserved.c`), `active_pm_latency_ms` defaults to `10 ms` (`SUNSTONE_GPU_APM_LATENCY_MS`) and `SUNSTONE_GPU_FW_CONFIG_FLAGS` defaults to zero for optional flags.

[State preparation](../../drivers/gpu/pvr_fw_state.c) enables compute context
switching in the per-OS word (bit 3) and selects the medium profile in
system flags (bits 18–16, value 2). These match `pvr_rogue_fwif.h`
lines 444–490 and 536–539. The A733 driver sets the hardware context
switch deadline at runtime offset 24 to `UINT32_MAX`
(`rgxfwutils.c:2347`, `config_kernel.h:23`). The host still times each
job from publication. Render and transfer switching stay disabled.
[Compute preemption evidence](../status/gpu.md)

## Production backend and historical bring-up image

In the current OS, `platform/a733/gpu_backend.c` drives the 29-step startup on every GPU `OPEN` using firmware buffers allocated from the OS device-memory pools (`platform/a733/gpu_reserved.c`).

The initial board bring-up evidence below was collected with the standalone `apps/gpu-power-id/fw-start.c` image (option `--fw-start`, bundle row 19), which has since been retired after the integrated OS GPU service superseded standalone bring-up images. That bring-up image staged 102,400 bytes of code, 20,480 bytes of data, and the 16 KiB MIPS page table in write-back RAM alongside 45 Normal-NC pages at `0x41c00000`, powered `CORE6` to status `8` within `200 ms`, verified identity `36.56.104.183`, wrote the timer-correlation record and secure configuration inside a `1.5 s` session window (preserving a `500 ms` margin before the monitor's `2 s` recovery), ran all 29 steps of `pvr_gpu_start.c`, and recorded progress before every 32-bit MMIO access under magic `GPUFWS01`.

## Checks and qualified figures

The standalone `apps/gpu-power-id/check.py --fw-start` harness and 29-step controller unit suite have been retired alongside the standalone bring-up image, and their results remain recorded in [gpu-firmware-start.jsonl](../evidence/gpu-firmware-start.jsonl) and [gpu-start.jsonl](../evidence/gpu-start.jsonl). The start sequence adds two 32-bit reads and a 40-byte write for timer correlation, two writes and two readbacks for secure configuration, and 18 extra 32-bit accesses from splitting 64-bit registers (24 register steps total).

| Figure | Value | Record |
| --- | --- | --- |
| Probe-read with the secure configuration | `CORE6` status `8` after `10,341 µs`, identity `36.56.104.183` before and after, run `19.9 ms` | [gpu-firmware-start.jsonl](../evidence/gpu-firmware-start.jsonl) `gpu-firmware-start-probe-read` |
| Firmware start inside the first job | 29 steps, `firmware_started == 1` within `669 µs` | [gpu-first-job.jsonl](../evidence/gpu-first-job.jsonl) `gpu-first-job-set29` |
| Host checks | 36 faults, 40 refusals, 11 image cases | `gpu-firmware-start-host-checks` |

## Limitations

- The firmware watchdog field remains zero. The host enforces job timeouts.
- A GPU register access that stalls on the bus still halts the CPU until watchdog reset or power removal.
