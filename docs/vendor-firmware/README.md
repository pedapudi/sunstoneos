# Vendor firmware and closed binaries

The vendor Linux image for the Allwinner A733 relies on two mask boot ROMs, the
first-stage loader `boot0`, the Trusted Firmware-A (TF-A) secure monitor BL31,
the system control processor (SCP) firmware, the GPU firmware, and the NPU
runtime libraries. SunstoneOS replaces some of these components, calls into
others, and loads a few unchanged. This directory documents each binary, pins
it by download URL, SHA-256, and byte size, and stores curated facts derived
from it under [data/](data/).

The overview below explains how the binaries fit together in the vendor boot
chain, which ones SunstoneOS uses, and which peripherals each binary programs.
The analysis documents listed in the [reading guide](#reading-guide) hold the
register-level detail. The tables from
[Fetch and verify the binaries](#fetch-and-verify-the-binaries) onward pin
40 files, mirrored in machine-readable form in [sources.json](sources.json).

## The vendor boot chain and runtime

On the vendor Linux system, the binaries run in seven stages.

1. **Boot ROM.** After reset, Cortex-A55 core 0 executes the fixed secure boot
   ROM (`FIXS-BROM`) at address `0x0`. It programs the CPU phase-locked loops
   (PLLs), routes the 512 KiB shared SRAM at `0x74000` to the CPU by setting
   bit 1 of `SYSCTRL 0x03000008`, and samples the FEL pad. FEL is the ROM's
   USB recovery protocol, served by the nonsecure boot ROM (`NS-BROM`) at
   `0x17000`. When FEL is not selected, the ROM copies `boot0` from storage to
   SRAM at `0x47000` and enters it in AArch32.
2. **boot0.** The first-stage loader configures the CPU PLLs, enables the DRAM
   and GPU supplies on the AXP8191 power-management IC (PMIC), and trains DRAM.
   It then parses the second-stage boot package (TOC1), which holds U-Boot,
   BL31, and the SCP image. `boot0` copies BL31 to `0x48000000` and the SCP
   image to DRAM at `0x48100000`, writes the DRAM size and trained parameters
   into the BL31 header, and warm-resets core 0 into BL31 in AArch64.
3. **BL31.** The Exception Level 3 (EL3) secure monitor initializes the GIC-600
   interrupt controller, marks most peripherals, clock registers, and DMA
   channels Nonsecure, and serves Power State Coordination Interface (PSCI)
   calls for core power. It enters U-Boot at EL1 and stays resident.
4. **U-Boot.** U-Boot clears `SYSCTRL 0x03000008` bit 1, handing the 512 KiB
   shared SRAM to the NPU. Immediately before launching Linux, it issues Secure
   Monitor Call (SMC) `0x8000ff10`, prompting BL31 to copy the SCP image into
   SRAM A2 and release the E902 RISC-V core that runs it.
5. **SCP firmware.** The SCP polls a hardware message box for BL31 requests. It
   implements system suspend and resume, power-off and reset through the PMIC,
   and wakeup-source routing. It contains no frequency-scaling or thermal code.
6. **GPU firmware.** The Linux GPU driver loads the PowerVR firmware into the
   GPU's internal MIPS processor and exchanges commands with it through
   shared-memory queues.
7. **NPU runtime.** The NPU loads no firmware. The `vipcore` kernel driver
   programs NPU registers, while user-space libraries `libVIPhal.so` and
   `libNBGlinker.so` load compiled models and reach the kernel driver through
   one `ioctl`.

SunstoneOS handles each binary as follows.

| Binary | Runs on | SunstoneOS | Analysis |
| --- | --- | --- | --- |
| Boot ROM (FIXS-BROM and NS-BROM) | Cortex-A55 core 0 | Uses ROM USB loading for bench images and the ROM card loader for autonomous boot | [Boot ROM and boot0](boot-rom-and-boot0.md) |
| boot0 | Cortex-A55 core 0, AArch32 | Calls its board-setup, DRAM-training, and interconnect routines from a RAM wrapper. Reimplements its package parser and BL31 handoff. The [card first stage](../designs/card-boot.md) patches the entry branch, length, and checksum to prepend a recovery gate | [Boot ROM and boot0](boot-rom-and-boot0.md) |
| BL31 | Every Cortex-A55 and Cortex-A76 core, EL3 | Replaces it with the SunstoneOS EL3 monitor, which reproduces the `CPU_ON` register sequence, BL31's cold-boot security writes (`include/a733_el3_security.h`), and MBUS restoration to 600 MHz (`include/a733_el3_mbus.h`) | [TF-A monitor](tf-a-monitor.md) |
| SCP firmware | E902 RISC-V core | Leaves the E902 stopped. Application cores handle CPU power, domains, and the PMIC directly. [Suspend and ownership transfer](../status/power-thermal.md) remain open | [SCP firmware](scp-firmware.md) |
| GPU firmware | GPU's internal MIPS processor | Loads the published image unmodified and reimplements the host driver from the open PowerVR driver | [GPU and NPU binaries](gpu-and-npu-binaries.md) |
| NPU runtime libraries | Linux user space | Never loads them on the board. The native NPU driver and model loader reimplement the kernel driver and libraries, using the binaries only as host format references | [GPU and NPU binaries](gpu-and-npu-binaries.md) |
| Radio firmware | AIC8800D80 radio | Uploads the firmware and board-specific patches over SDIO. Native FreeRTOS services handle Wi-Fi and Bluetooth requests | [Radio firmware](../radio-firmware.md) |

## Native driver ownership and deferred replacements

Register programming, DMA ownership, interrupts, timeouts, and fault recovery
belong in SunstoneOS. Open-source driver logic is adapted to FreeRTOS where it
fits. The OS retains the existing GPU and radio firmware on their dedicated
processors and retains `boot0` DRAM training. The [NPU compiler](../npu-compiler.md)
runs on the development host while the board executes precompiled graphs with
the native loader. Replacing that compiler is
[deferred](https://github.com/pedapudi/sunstoneos/issues/12).

Because the native boot path omits U-Boot and BL31, SunstoneOS performs both
required platform steps itself. Every EL3 monitor entry applies
[BL31's cold-boot security writes](tf-a-monitor.md#cold-boot-register-writes)
(`include/a733_el3_security.h`), and the NPU startup sequencer clears
`SYSCTRL 0x03000008` bit 1 to select the [NPU SRAM route](../reference-backsolve-npu.md)
before opening the controller.

Open driver integration work connects remaining media peripherals to native
applications.

1. Verify [G2D conversion](../g2d-os.md#camera-frame-conversion) with actual
   JPEG output and varying chroma, and integrate [ISP0 and VIPP](../status/camera-isp.md)
   with the buffer owner using replay before qualifying live sensor input.
2. Verify [I2S0 transmit](../status/audio.md) with an external receiver, then
   add I2S3 HDMI playback with underrun recovery and DMA retirement checks.
3. Complete the [DSI and DisplayPort services](../status/display-g2d.md) and
   coordinate the shared USB and DisplayPort PHY before switching modes.

## Reading guide

- [Boot ROM and boot0](boot-rom-and-boot0.md) covers the ROM reset path,
  boot-media and FEL dispatch, CPU PLL rates, `boot0` PMIC rails, DRAM
  training, package parsing, and handoff.
- [TF-A monitor](tf-a-monitor.md) covers BL31's memory map, cold-boot register
  writes, PSCI power sequences, GIC setup, SMC services, and the SCP start.
- [SCP firmware](scp-firmware.md) covers E902 startup, the message-box
  protocol, system suspend and resume, power-off, wakeup sources, and DRAM
  retention.
- [GPU and NPU binaries](gpu-and-npu-binaries.md) covers the GPU firmware
  container and host interface alongside the NPU libraries, driver commands,
  model format, and feature database.
- [Radio firmware](../radio-firmware.md) covers AIC8800D80 artifact selection,
  SDIO upload, and startup.
- [microSD packaging](../microsd-boot-package.md) covers the TOC1 boot-package
  format and packer comparison.
- [Action plan](action-plan.md) tracks the 18 SunstoneOS actions derived from
  these binary analyses and the three reference backsolves.

Three reference backsolve documents derive bring-up sequences from these
binaries, the vendor sources, and the hardware manuals, and compare them step
by step with SunstoneOS.

- [CPU backsolve](../reference-backsolve-cpu.md) covers secondary-core
  power-up, EL3 and GIC setup, idle, and frequency scaling.
- [GPU backsolve](../reference-backsolve-gpu.md) covers the vendor GPU state
  from cold boot to firmware start.
- [NPU backsolve](../reference-backsolve-npu.md) covers NPU power, clocks,
  reset, shared-SRAM routing, and initialization.

### Terms used across the documents

- **CPUS domain.** The always-on subsystem at `0x07000000`. It holds the E902
  core, PRCM, RTC, S_TIMER, S_UART, S_TWI, S_MBOX, and PCK-600.
- **PRCM.** The CPUS-domain clock and power controller at `0x07010000`. The
  manual memory map calls it `S_PRCM` and the vendor clock driver calls it
  `R_CCU`.
- **CPUIDLE.** The block at `0x07050000` holding per-core power requests and
  status words.
- **PCK-600 PPU.** One Power Policy Unit per power domain at
  `0x07060000 + 0x1000·n`. Domain 4 is the NPU, domain 5 is GPU top (`TOP5`),
  and domain 6 is GPU core (`CORE6`).
- **SYSCTRL.** The system control block at `0x03000000`. Offset `+0x08` bit 1
  routes the shared SRAM, and `+0x24` holds the chip version.
- **SCP.** The system control processor, an E902 RISC-V core. Allwinner's older
  name for its firmware is `arisc` or `AR100`.
- **BVNC.** The PowerVR GPU revision identifier (`36.56.104.183` on the A733).
- **NBG.** A Network Binary Graph, the compiled model container for the NPU.

## Evidence labels and citations

Every document labels each fact with one of three primary labels.

- **observed.** Read directly from the instructions or data of the binary at
  the cited location.
- **confirmed on a board.** Verified by a read on an A733 board, naming the
  evidence directory under `~/.cache/sunstoneos/evidence/`.
- **inferred.** Concluded from observed facts, hardware manuals, or vendor
  sources when the binary alone does not prove the claim.

Two documents add specialized labels. The TF-A monitor document marks code
matching TF-A v2.5 structure as **upstream**. The GPU and NPU document marks
facts taken from published driver source as **source**, and facts parsed from
the GPU firmware container as the open loader reads it as **container**.

A citation `HASH@X` names a binary by the first eight hexadecimal digits of its
SHA-256 digest and gives a location `X`.

| Binary | Hash prefix | Load address | Meaning of `X` |
| --- | --- | --- | --- |
| Boot ROM captured on the board | `a8e31821` | `0x0` | ROM address, equal to the file offset |
| Published FIXS-BROM | `3a2a7d28` | `0x0` | ROM address, equal to the file offset |
| Published NS-BROM | `95be69c9` | `0x17000` | ROM address (file offset = address − `0x17000`) |
| boot0 | `829ea8e3` | `0x47000` | Load address, as in its inventories (file offset = address − `0x47000`) |
| BL31 (`monitor.fex`) | `8af16b86` | `0x48000000` | File offset (address = `0x48000000` + offset) |
| SCP firmware (`scp.fex`) | `07e6b976` | `0x40004000` in the E902 view | File offset (E902 address = `0x40004000` + offset) |
| GPU firmware | `1db1c399` | Loaded by segment | File offset in the container |
| `libVIPhal.so`, `libNBGlinker.so` | `3ed5357b`, `82f049b0` | Shared objects | File offset, equal to the virtual address |
| `nbinfo` | `5ef6bb4f` | `0x400000` | File offset (virtual address − `0x400000`) |

Within one document, a bare `@X` cites the binary that the section describes.

## Peripherals each binary programs

This table merges the memory-mapped I/O (MMIO) inventories of the four binaries
whose code SunstoneOS analyzes, recorded in
[brom-mmio.json](data/brom-mmio.json), [boot0-mmio.json](data/boot0-mmio.json),
[tf-a-monitor-mmio.json](data/tf-a-monitor-mmio.json), and
[scp-mmio.json](data/scp-mmio.json). **W** means the binary writes at least one
register in the block, **R** means it only reads, and a dash means the
inventory lists no access.

| Peripheral | Base | Boot ROM | boot0 | BL31 | SCP |
| --- | --- | :---: | :---: | :---: | :---: |
| GPIO | `0x02000000` | — | W | W | — |
| CCU | `0x02002000` | W | W | W | W |
| NSI interconnect | `0x02020000` | — | W | — | W |
| SPC | `0x02054000` | — | — | W | — |
| UART0 | `0x02500000` | — | — | W | — |
| GPADC0 | `0x02521000` | — | W | — | — |
| SYSCTRL | `0x03000000` | W | W | W | W |
| CPUX message box | `0x03004000` | — | — | W | W |
| SID (eFuse) | `0x03006000` | R | — | W | R |
| TIMER0 | `0x03009000` | — | — | W | — |
| GIC-600 | `0x03400000` | — | — | W | — |
| Window below the NAND controller | `0x04000000` | — | — | R | — |
| DMAC1, DMAC0 | `0x04024000`, `0x04601000` | — | — | W | — |
| USB0, USB1 | `0x04100000`, `0x04200000` | — | — | W | R |
| S_SPC, S_TZMA | `0x07002000`, `0x07003000` | — | — | W | — |
| PRCM | `0x07010000` | W | W | W | W |
| S_WDG | `0x07021000` | W | — | — | W |
| S_TWD | `0x07022000` | W | — | — | — |
| S_INTC | `0x07024000` | — | W | — | W |
| S_GPIO (port L) | `0x07025000` | — | — | — | W |
| E902 configuration | `0x07032000` | — | — | W | W |
| CPUIDLE | `0x07050000` | R | — | W | W |
| PCK-600 PPUs | `0x07060000` | — | — | — | W |
| S_UART0, S_TWI0 | `0x07080000`, `0x07083000` | — | — | — | W |
| RTC | `0x07090000` | W | W | W | W |
| S_TIMER | `0x07091000` | — | — | — | W |
| S_MBOX | `0x07094000` | — | — | W | W |
| CPU_SUBSYS_CTRL | `0x08000000` | — | W | W | W |
| System counter | `0x08010000`, `0x08020000` | W | — | — | W |
| CPU_PLL_CFG | `0x08870000` | W | W | — | W |
| SMC0, SMC1 | `0x0a000000`, `0x0a010000` | — | — | W | W |
| DRAM controllers | `0x0a020000`–`0x0a040000`, `0x0a100000`, `0x0a500000` | — | — | — | W |
| DRAM PHY | `0x0a900000`, PHY memory `0x0aa40000` | — | — | — | W |
| E902 interrupt controller | `0xe0800000`, core-local | — | — | — | W |

The boot ROM and `boot0` inventories come from a constant-address scan, which
misses accesses through a computed base. Their individual documents describe
the omitted accesses, including the boot ROM storage and USB controllers and
`boot0`'s PMIC bus, SD controller, DRAM controller, and PHY. The BL31 and SCP
inventories also cover accesses through tables and loops.

The remaining binaries add no SoC MMIO row.

- **GPU firmware.** Its license forbids disassembly, so the registers it
  programs internally are not analyzed. Host-side register writes come from the
  open GPU driver and are described in [gpu-start.md](../gpu-start.md).
- **NPU libraries.** They contain no NPU register address. `libNBGlinker.so`
  reads four identity registers through the kernel driver's register-read
  command. The kernel driver source holds every NPU register sequence for the
  window at `0x03600000`.
- **Radio firmware.** It runs on the radio's own processor and communicates
  with the SoC only over SDIO.

None of the four analyzed binaries writes a PCK-600 power domain at cold boot.
The vendor Linux drivers power the GPU and NPU domains, and the SCP turns every
domain on only when resuming from system suspend.

## Fetch and verify the binaries

Cache paths are relative to `~/.cache/sunstoneos`, or to `$SUNSTONE_CACHE` when
that variable is set.

```sh
python3 tools/fetch-vendor-firmware.py                 # fetch and verify every downloadable item
python3 tools/fetch-vendor-firmware.py --check         # verify the cache; no network access
python3 tools/fetch-vendor-firmware.py --only monitor  # restrict either mode to named items
```

Each item uses one of four acquisition methods.

- **Download.** The tool fetches the pinned URL into a temporary file beside
  the cache path and renames it into place only when both its SHA-256 and byte
  size match. A mismatch stops the run and leaves the cache unchanged.
- **Derived.** The tool decodes the item from another pinned item and verifies
  the result the same way. Both boot ROM binaries are decoded from published
  hexadecimal dumps.
- **Board.** The item is captured directly from a board. The tool prints the
  recorded procedure, tool identity, and expected hash.
- **Manual.** The item requires a browser session or external archive download.
  The tool prints the retrieval steps.

A verified file is skipped on later runs so nothing is downloaded twice. An
existing file with a different hash is reported and kept so you can move it
aside before re-fetching. Passing `--check` exits with status 1 when any cached
item differs or any downloadable or derived item is missing, and reports a
missing board or manual item without failing.

[checks/vendor-firmware-sources.py](../../checks/vendor-firmware-sources.py)
validates the manifest schema and confirms that this page lists every item with
its full SHA-256 hash. It also cross-checks every item shared with
`sources.lock.json` and resolves every local link without downloading files.
Pass `--offline` to skip remote checks.

## Commit only inventories derived from the binaries

The binary files listed here stay in the local cache. Keep raw binaries,
decoded ROM images, disassembly listings, and extracted strings beyond short
identifiers out of tracked Git source.

Curated facts derived from a vendor binary belong under
`docs/vendor-firmware/data/` as function, register-access, message-ID, and
table inventories. Each inventory names the binary's SHA-256 from this page,
cites file offsets, and describes behavior in original prose. Add any new
binary to [sources.json](sources.json) and to the tables below before an
inventory cites it.

An image that embeds the GPU firmware must be distributed with
`LICENSE.powervr`, as described under [Licenses](#licenses).

## Boot ROM

The A733 has two mask ROMs. The fixed secure boot ROM (`FIXS-BROM`) at
addresses `0x0` to `0x10fff` runs first after reset and selects either a boot
device or USB FEL. The nonsecure boot ROM (`NS-BROM`) at `0x17000` to `0x21fff`
implements the USB FEL device protocol.

The [sunxi-blobs repository](https://github.com/smaeul/sunxi-blobs/tree/42aabf4f2c93158a0cd88a000f9af56ce024882a/sun60iw2p1)
publishes dumps of both ROMs at revision
`42aabf4f2c93158a0cd88a000f9af56ce024882a`. Each dump is an `xxd` listing whose
binary equals the concatenated hexadecimal columns with the offset and ASCII
columns removed.

The secure ROM captured from the attached board differs from the published
`FIXS-BROM` in thirteen words within the first 1 KiB, while the reset and
redirect instructions through `0x228` match. Board recovery checks use the
board capture. The published `NS-BROM` has not been compared against a board
capture.

| Item | Role | Pinned source | Bytes | SHA-256 |
| --- | --- | --- | ---: | --- |
| `fixs-brom-hex` | Published hexadecimal dump of the A733 fixed secure boot ROM (FIXS-BROM, addresses 0x0-0x10fff) | [blob.hex](https://raw.githubusercontent.com/smaeul/sunxi-blobs/42aabf4f2c93158a0cd88a000f9af56ce024882a/sun60iw2p1/fixs-brom/blob.hex) | 330,752 | `a7fc3c6ffe6254fb77929eb407edcf88d7925a64b4a968964a0ed79815373fc8` |
| `fixs-brom` | Binary decoded from the published FIXS-BROM dump; differs from the ROM captured on the board | Decoded from `fixs-brom-hex` | 69,632 | `3a2a7d289951f61095afdabe7813b067295223ce588c422d64200fc7e4431eb1` |
| `ns-brom-hex` | Published hexadecimal dump of the A733 nonsecure boot ROM (NS-BROM, addresses 0x17000-0x21fff), which holds the USB FEL implementation | [blob.hex](https://raw.githubusercontent.com/smaeul/sunxi-blobs/42aabf4f2c93158a0cd88a000f9af56ce024882a/sun60iw2p1/ns-brom/blob.hex) | 214,016 | `7bd968d6323c54a457184d78e7cd6e1a851a5cceb1b504558407dd3eff7eaf15` |
| `ns-brom` | Binary decoded from the published NS-BROM dump; not yet compared with a board capture | Decoded from `ns-brom-hex` | 45,056 | `95be69c916846a8259578565f3193a6b9ab0625294d5374f3dc6c2f667fc6169` |
| `board-secure-rom` | Secure boot ROM (addresses 0x0-0x10fff) copied from the board over USB FEL; thirteen words in its first 1 KiB differ from the published FIXS-BROM | Board capture (see [procedure](#reproduce-the-board-rom-capture)) | 69,632 | `a8e31821e8a1611d75867825914c58373c732742cb8f2235e8168c1d7e93b5aa` |

### Reproduce the board ROM capture

The board coordinator runs this procedure, while workers never open USB
directly. It requires a board in FEL mode, the per-port board lock from
`tools/usb-access.py`, and `sunxi-fel` built by `tools/build-sunxi-fel.py` from
the `sunxi-tools` entry of `sources.lock.json` with its four A733 patches
(SHA-256 `4a54cdc179baafbdecac47eb85714c3745d6d9952e05b482c7016afd4b22bf3e`).

Because FEL refuses a direct read of address `0x0`, the board CPU copies the
ROM into SRAM at `0x52000` with `memmove`. The `memmove` helper uses 128 bytes
at `0x71000`. Both areas are saved first and restored afterwards. `DEV` is the
board's USB bus and device pair, such as `3:64`.

```sh
sunxi-fel -d DEV read 0x71000 128 scratch.bin read 0x52000 1024 buffer.bin
sunxi-fel -d DEV memmove 0x52000 0x0 1024 read 0x52000 1024 rom-prefix.bin
sunxi-fel -d DEV write 0x52000 buffer.bin write 0x71000 scratch.bin

sunxi-fel -d DEV read 0x71000 128 scratch2.bin read 0x52000 68608 buffer2.bin
sunxi-fel -d DEV memmove 0x52000 0x400 68608 read 0x52000 68608 rom-remainder.bin
sunxi-fel -d DEV write 0x52000 buffer2.bin write 0x71000 scratch2.bin

cat rom-prefix.bin rom-remainder.bin > physical-rom.bin
sha256sum physical-rom.bin
```

Read both restored areas back and compare them against the saved files. The
combined image is 69,632 bytes with SHA-256
`a8e31821e8a1611d75867825914c58373c732742cb8f2235e8168c1d7e93b5aa`. The
procedure issues no reset. The recorded capture lives under
`~/.cache/sunstoneos/evidence/rom-copy-20261016-084055/`, with each FEL
transaction in `session.json` and `remainder-session.json`.

## Boot package from the board build repository

The [orangepi-build repository](https://github.com/orangepi-xunlong/orangepi-build/tree/a95129bf30ea11886cc35f08ebb3e69695a26656/external/packages/pack-uboot/sun60iw2/bin)
at revision `a95129bf30ea11886cc35f08ebb3e69695a26656` supplies the vendor
binaries for the A733 (`sun60iw2`). Its `boot_package.cfg` builds the
second-stage TOC1 package from three entries.

- `u-boot.fex`, built from the board U-Boot source pinned in `sources.lock.json`
  as `board-uboot` (no prebuilt copy is stored in the vendor directory).
- `monitor.fex`, the vendor build of Trusted Firmware-A BL31, the EL3 secure
  monitor.
- `scp.fex`, the firmware of the system control processor, an E902 RISC-V core.

`boot0` is the first-stage loader that the ROM reads from storage. It sets up
clocks and the PMIC and trains DRAM, and no separate A733 DRAM initialization
binary exists in the repository. `tools/prepare-ddr.py` runs the DRAM routines
of the pinned Zero 3W `boot0` from RAM, and autonomous card boot runs `boot0`
behind the recovery gate. `tools/prepare-microsd-boot.py` packs the microSD
boot package with `tools/toc_package.py` by default and uses the vendor packer
`dragonsecboot` only as an optional cross-check under `--packer`, as described
in [microSD packaging](../microsd-boot-package.md). The vendor monitor, SCP
firmware, and the 1800M Zero 3W `boot0` serve as references for CPU,
power-domain, and GPU sequences. The four `boot0` builds for other boards and
media complete the pinned directory and are unused by SunstoneOS.

| Item | Role | Pinned source | Bytes | SHA-256 |
| --- | --- | --- | ---: | --- |
| `boot0-sdcard-orangepizero3w` | boot0, the first-stage loader the boot ROM reads from storage (Thumb-2, load address 0x47000) for SD boot on the Orange Pi Zero 3W; it trains DRAM, so it is also the only DRAM initialization binary SunstoneOS uses | [boot0_sdcard_orangepizero3w.fex](https://raw.githubusercontent.com/orangepi-xunlong/orangepi-build/a95129bf30ea11886cc35f08ebb3e69695a26656/external/packages/pack-uboot/sun60iw2/bin/boot0_sdcard_orangepizero3w.fex) | 245,760 | `829ea8e3b65d71a02f2d0e094bc073de3a10869f948f62db49dbf023d07fabe3` |
| `boot0-sdcard-orangepizero3w-1800m` | boot0, the first-stage loader the boot ROM reads from storage (Thumb-2, load address 0x47000) for SD boot on the Orange Pi Zero 3W, variant named 1800M; it differs from the default variant only in its DRAM parameter tables, DRAM training code and checksum | [boot0_sdcard_orangepizero3w_1800M.fex](https://raw.githubusercontent.com/orangepi-xunlong/orangepi-build/a95129bf30ea11886cc35f08ebb3e69695a26656/external/packages/pack-uboot/sun60iw2/bin/boot0_sdcard_orangepizero3w_1800M.fex) | 245,760 | `d2a9bcccf012dce554c4613cf3e2e4256fe9863f6215afbe979aca891d4a6e27` |
| `boot0-sdcard` | boot0, the first-stage loader the boot ROM reads from storage (Thumb-2, load address 0x47000) for SD boot, generic board; not used or analysed by SunstoneOS, recorded to pin the complete vendor directory | [boot0_sdcard.fex](https://raw.githubusercontent.com/orangepi-xunlong/orangepi-build/a95129bf30ea11886cc35f08ebb3e69695a26656/external/packages/pack-uboot/sun60iw2/bin/boot0_sdcard.fex) | 245,760 | `a1ed6f1b8c4f5d98c29febefdc7203e5c442c2d1b841d204278b62ad56a70fd2` |
| `boot0-sdcard-a733` | boot0, the first-stage loader the boot ROM reads from storage (Thumb-2, load address 0x47000) for SD boot, A733 reference board; not used or analysed by SunstoneOS, recorded to pin the complete vendor directory | [boot0_sdcard_a733.fex](https://raw.githubusercontent.com/orangepi-xunlong/orangepi-build/a95129bf30ea11886cc35f08ebb3e69695a26656/external/packages/pack-uboot/sun60iw2/bin/boot0_sdcard_a733.fex) | 245,760 | `9213f1c56ef932930d43b5751e8937bea0e9ae7460ec16187cc1b0dffdb75345` |
| `boot0-spinor-a733` | boot0, the first-stage loader the boot ROM reads from storage (Thumb-2, load address 0x47000) for SPI NOR boot, A733 reference board; not used or analysed by SunstoneOS, recorded to pin the complete vendor directory | [boot0_spinor_a733.fex](https://raw.githubusercontent.com/orangepi-xunlong/orangepi-build/a95129bf30ea11886cc35f08ebb3e69695a26656/external/packages/pack-uboot/sun60iw2/bin/boot0_spinor_a733.fex) | 237,568 | `7f0babc242c1e4614c7243bd2c45a980e4385727ffbb544a7c8f2d324cf8dc07` |
| `boot0-ufs-a733` | boot0, the first-stage loader the boot ROM reads from storage (Thumb-2, load address 0x47000) for UFS boot, A733 reference board; not used or analysed by SunstoneOS, recorded to pin the complete vendor directory | [boot0_ufs_a733.fex](https://raw.githubusercontent.com/orangepi-xunlong/orangepi-build/a95129bf30ea11886cc35f08ebb3e69695a26656/external/packages/pack-uboot/sun60iw2/bin/boot0_ufs_a733.fex) | 245,760 | `c5729d90686acfe7db9c649010c8026355fec212e72455e9eda6d17087c0942f` |
| `boot0-ufs-orangepizero3w` | boot0, the first-stage loader the boot ROM reads from storage (Thumb-2, load address 0x47000) for UFS boot on the Orange Pi Zero 3W; not used or analysed by SunstoneOS, recorded to pin the complete vendor directory | [boot0_ufs_orangepizero3w.fex](https://raw.githubusercontent.com/orangepi-xunlong/orangepi-build/a95129bf30ea11886cc35f08ebb3e69695a26656/external/packages/pack-uboot/sun60iw2/bin/boot0_ufs_orangepizero3w.fex) | 245,760 | `7046c43d43b3b2e47452ccb6d5db935e109dc9ca7bde7d2ab90105e7901998b3` |
| `monitor` | Vendor TF-A BL31 secure monitor (AArch64, load address 0x48000000), version string v2.5(debug):7dddb263a-dirty, built 30 December 2024; source not published | [monitor.fex](https://raw.githubusercontent.com/orangepi-xunlong/orangepi-build/a95129bf30ea11886cc35f08ebb3e69695a26656/external/packages/pack-uboot/sun60iw2/bin/monitor.fex) | 78,609 | `8af16b86ae8e2eff634a3ebca76a8cdf3c10b3540387573d46c3d785545b2632` |
| `scp` | Vendor system control processor (SCP) firmware for the E902 RISC-V core, derived from the arisc (AR100) firmware; runs system suspend, resume, power-off and reset; source not published | [scp.fex](https://raw.githubusercontent.com/orangepi-xunlong/orangepi-build/a95129bf30ea11886cc35f08ebb3e69695a26656/external/packages/pack-uboot/sun60iw2/bin/scp.fex) | 105,912 | `07e6b97628101963e7944e012948c4bdf721f914bad347acd7dfbde89db42749` |
| `boot-package-cfg` | Vendor boot-package list: u-boot.fex, monitor.fex and scp.fex in that order, with OP-TEE disabled | [boot_package.cfg](https://raw.githubusercontent.com/orangepi-xunlong/orangepi-build/a95129bf30ea11886cc35f08ebb3e69695a26656/external/packages/pack-uboot/sun60iw2/bin/boot_package.cfg) | 209 | `09bd43f68e54c0746b5130a3acf37fd38191d9187e329e2b78711561b6f9d918` |
| `sys-config` | Vendor board configuration read by boot0 and U-Boot (power mode, DRAM and pin settings) | [sys_config.fex](https://raw.githubusercontent.com/orangepi-xunlong/orangepi-build/a95129bf30ea11886cc35f08ebb3e69695a26656/external/packages/pack-uboot/sun60iw2/bin/sys_config/sys_config.fex) | 5,006 | `eb598823d947fa39d0cf2102051b921d10f41b26538103b9fa3a266c6a486a29` |
| `u-boot-dts` | Vendor U-Boot device tree source for sun60iw2 (T736 demo board description) | [u-boot-current.dts](https://raw.githubusercontent.com/orangepi-xunlong/orangepi-build/a95129bf30ea11886cc35f08ebb3e69695a26656/external/packages/pack-uboot/sun60iw2/bin/dts/u-boot-current.dts) | 239,512 | `bd8e32740bc1c25532f28cae7860c61f07506dfc53a672d9726d2fd7ea71ff0c` |
| `dragonsecboot` | Vendor boot-package packer (x86-64 Linux executable) that builds the TOC1 package from a boot_package.cfg list | [dragonsecboot](https://raw.githubusercontent.com/orangepi-xunlong/orangepi-build/a95129bf30ea11886cc35f08ebb3e69695a26656/external/packages/pack-uboot/tools/dragonsecboot) | 9,105,656 | `e5f9076504a0ccde29c5978bcfc341c1c5ac02d947c47b849a5e8d26433545f6` |

## GPU firmware

The PowerVR firmware runs on the GPU's internal MIPS processor. SunstoneOS
selects it by the board's BVNC identifier, 36.56.104.183, and stages it from
memory, as described in the [GPU record](../gpu.md#matching-firmware-runs-on-an-internal-mips-processor).
Imagination publishes it in its
[linux-firmware repository](https://gitlab.freedesktop.org/imagination/linux-firmware/-/tree/8a58f81883f7be458daa34e418cc4079f995b279)
at revision `8a58f81883f7be458daa34e418cc4079f995b279`. The repository's
`WHENCE` file lists it as version 1.1.OS@6976702 under `LICENSE.powervr`.

The firmware license forbids reverse engineering, decompilation, and
disassembly. Its host interfaces come from the open host driver in the
[board kernel](https://github.com/orangepi-xunlong/linux-orangepi/tree/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/gpu/imagination),
whose firmware structures the GPU record pins by file hash. The vendor Linux
build loads a different firmware file (`rgx.fw`) from its driver package, which
SunstoneOS does not use.

| Item | Role | Pinned source | Bytes | SHA-256 |
| --- | --- | --- | ---: | --- |
| `gpu-firmware` | Imagination PowerVR firmware for BVNC 36.56.104.183 (ELF32 MIPS, version 1.1 build 6976702); SunstoneOS loads it into the GPU's internal MIPS processor | [rogue_36.56.104.183_v1.fw](https://gitlab.freedesktop.org/imagination/linux-firmware/-/raw/8a58f81883f7be458daa34e418cc4079f995b279/powervr/rogue_36.56.104.183_v1.fw) | 131,072 | `1db1c399c17401d1f79d46c880db81c724d748c784d4639433b076aba2f9c0d2` |
| `gpu-firmware-license` | LICENSE.powervr, the redistribution terms of the PowerVR firmware | [LICENSE.powervr](https://gitlab.freedesktop.org/imagination/linux-firmware/-/raw/8a58f81883f7be458daa34e418cc4079f995b279/LICENSE.powervr) | 2,190 | `1c9aa6bd6703a7ce1cdb879542fa1d8aca115a327bd819b193c971de9c53f402` |
| `gpu-firmware-whence` | WHENCE index of the Imagination firmware repository; lists the BVNC 36.56.104.183 firmware as version 1.1.OS@6976702 under LICENSE.powervr | [WHENCE](https://gitlab.freedesktop.org/imagination/linux-firmware/-/raw/8a58f81883f7be458daa34e418cc4079f995b279/WHENCE) | 341,319 | `ec86d7649ff9e80e728b129dd725db1728f8a441cf342f1715c0a76dcf8146c3` |

## NPU runtime, models and compiler

The [AI SDK](https://github.com/ZIFENG278/ai-sdk/tree/fc90006d0f6569da2f6726c2d8395877686f5aca)
at revision `fc90006d0f6569da2f6726c2d8395877686f5aca` provides the Linux NPU
runtime libraries, a model inspector, and compiled sample models. SunstoneOS
never loads those Linux libraries. Their instructions and debug information
establish the compiled-model format, checksum, relocation, and command-ring
encodings that the native loader implements (see the [NPU record](../npu.md)).
A second compiled model from
[TIM-VX](https://github.com/VeriSilicon/TIM-VX/tree/702715d714277376d7ff466b7b72833ff57564c1)
provides independent checksum evidence.

The compiler is an x86-64 Docker image published as a shared archive on the
Allwinner file server, linked from the
[Radxa setup instructions](https://docs.radxa.com/en/cubie/a7s/app-dev/npu-dev/cubie-acuity-env).
Its direct link requires a browser sharing session, so the archive is a manual
item. [tools/npu-compiler.lock.json](../../tools/npu-compiler.lock.json) pins
the nested archive, the image and the loaded image identity, and the
[compiler record](../npu-compiler.md) describes its use.

| Item | Role | Pinned source | Bytes | SHA-256 |
| --- | --- | --- | ---: | --- |
| `npu-libviphal` | AI SDK VIPLite 2 hardware-abstraction library (AArch64 Linux shared object); inspected for the ring-descriptor encoder | [libVIPhal.so](https://raw.githubusercontent.com/ZIFENG278/ai-sdk/fc90006d0f6569da2f6726c2d8395877686f5aca/viplite-tina/lib/aarch64-none-linux-gnu/v2.0/libVIPhal.so) | 39,416 | `3ed5357b26bd6c4fb68fbdc0b21d637227dda711d1fe67b9e28accdc48bb11f2` |
| `npu-libnbglinker` | AI SDK VIPLite 2 network loader library (AArch64 Linux shared object); inspected for model loading and address relocation | [libNBGlinker.so](https://raw.githubusercontent.com/ZIFENG278/ai-sdk/fc90006d0f6569da2f6726c2d8395877686f5aca/viplite-tina/lib/aarch64-none-linux-gnu/v2.0/libNBGlinker.so) | 174,728 | `82f049b0ed0065dd4d443e37eeb1edfcbef24457c9c24e36170d64d5b748ca66` |
| `npu-nbinfo` | AI SDK model inspection tool (x86-64 Linux executable with DWARF types); establishes the compiled model container layout | [nbinfo](https://raw.githubusercontent.com/ZIFENG278/ai-sdk/fc90006d0f6569da2f6726c2d8395877686f5aca/tools/nbinfo) | 187,008 | `5ef6bb4f1590e0d1b9603506574bee09321d6159e32a6b3aaef66148085b2639` |
| `npu-sdk-shufflenet-model` | AI SDK compiled ShuffleNetV2 UINT8 model (format 0x1001e); the reference fixture for model inspection, checksum and loading | [network_binary.nb](https://raw.githubusercontent.com/ZIFENG278/ai-sdk/fc90006d0f6569da2f6726c2d8395877686f5aca/examples/vpm_run/operator/v3/network_binary.nb) | 964,224 | `fc0d50bdc863e4dfc74eef6dad9d34655c560e759a2f426979a01c505fa9b95f` |
| `npu-sdk-lenet-model` | LeNet UINT8 classifier with binary16 Softmax output (0x10020), for host emulation | [lenet.nb](https://raw.githubusercontent.com/ZIFENG278/ai-sdk/fc90006d0f6569da2f6726c2d8395877686f5aca/examples/lenet/model/v3/lenet.nb) | 444,152 | `e5ecb51bdbea030e3a2c21af7f03df702b0e89e55b15fb9115a054382077136b` |
| `npu-sdk-lenet-input` | LeNet sample input for host emulation | [lenet.dat](https://raw.githubusercontent.com/ZIFENG278/ai-sdk/fc90006d0f6569da2f6726c2d8395877686f5aca/examples/lenet/input_data/lenet.dat) | 784 | `94914cb610401a7685447ec268c0e14d4c78b156997ab3fc8c44d27bd7221591` |
| `npu-sdk-older-model` | AI SDK compiled model in the older format 0x10014; the checksum verifier refuses it | [network_binary.nb](https://raw.githubusercontent.com/ZIFENG278/ai-sdk/fc90006d0f6569da2f6726c2d8395877686f5aca/examples/vpm_run/operator/v2/network_binary.nb) | 997,120 | `1adb8a4358a1411009c649d0ff42c6c29f11911ce44c1be2c037cc0dcac0858d` |
| `npu-sdk-model-input` | AI SDK sample input tensor for the ShuffleNetV2 model (150,528 bytes) | [input_0.dat](https://raw.githubusercontent.com/ZIFENG278/ai-sdk/fc90006d0f6569da2f6726c2d8395877686f5aca/examples/vpm_run/operator/input_0.dat) | 150,528 | `d38c22c2007db314572c9ddfeb513a9f3d11ec99e8deec0f65bc91481502f1b9` |
| `npu-timvx-model` | TIM-VX compiled convolution, ReLU and max-pool FP32 model (format 0x1001e, target 0xba); independent checksum evidence; the A733 assembler refuses its target | [conv2d_relu_maxpool2d_fp32.nbg](https://raw.githubusercontent.com/VeriSilicon/TIM-VX/702715d714277376d7ff466b7b72833ff57564c1/samples/nbg_runner_pybind/examples/models/conv2d_relu_maxpool2d_fp32.nbg) | 9,152 | `e898680018e90837ec6941c9f0fa5566bde8876ac29a366d9ee53469342cb276` |
| `npu-acuity-compiler` | Allwinner NPU compiler package: Docker image archive with ACUITY 6.30.22 and Vivante IDE 5.11.0 (x86-64 host tool, 2.9 GB) | [Sharing page](https://netstorage.allwinnertech.com:5001/sharing/Mh23BhPHq), manual download | 2,903,273,080 | `d876a96a74905b92d09ae5681256dd5fc6c430b0ebbd612097142473ec87e287` |

## Radio firmware

The AIC8800D80 radio provides Wi-Fi and Bluetooth, and the host uploads its
firmware over SDIO. The native loader uploads the Bluetooth data, patch, and
patch table, followed by one Wi-Fi image chosen by the chip revision, as
described in the [radio firmware record](../radio-firmware.md). The Bluetooth
files and the non-H Wi-Fi image come from
[linux-firmware](https://gitlab.com/kernel-firmware/linux-firmware/-/tree/8d279b943f1f55a9be0dfbe8df7329e4a233791f/aic/aic8800d80)
at revision `8d279b943f1f55a9be0dfbe8df7329e4a233791f`. The H Wi-Fi image, which
`linux-firmware` lacks, comes from the
[Orange Pi firmware repository](https://github.com/orangepi-xunlong/firmware/tree/dc163b0ed2e0272d9ee31977a0e0a04884f0ae61/aic8800d80)
at revision `dc163b0ed2e0272d9ee31977a0e0a04884f0ae61`. The combined image,
RF-test image, and user configuration live in that repository as well, and the
native loader loads none of them.

| Item | Role | Pinned source | Bytes | SHA-256 |
| --- | --- | --- | ---: | --- |
| `radio-bt-adid` | AIC8800D80 Bluetooth ADID data (U02), uploaded to radio address 0x00201940 | [fw_adid_8800d80_u02.bin](https://gitlab.com/kernel-firmware/linux-firmware/-/raw/8d279b943f1f55a9be0dfbe8df7329e4a233791f/aic/aic8800d80/fw_adid_8800d80_u02.bin) | 1,708 | `a526cbd02fcdc495f049f3ad6b5933cb08cd984b16790c716a060d582fee1a56` |
| `radio-bt-patch` | AIC8800D80 Bluetooth patch (U02), uploaded to radio address 0x001e0000 | [fw_patch_8800d80_u02.bin](https://gitlab.com/kernel-firmware/linux-firmware/-/raw/8d279b943f1f55a9be0dfbe8df7329e4a233791f/aic/aic8800d80/fw_patch_8800d80_u02.bin) | 28,468 | `be3d13e5cf1adb18a57dc829da34f6bf9450ace5c92b8d9baa39f55ba310318f` |
| `radio-bt-patch-table` | AIC8800D80 Bluetooth patch table (U02): seven records of address/value pairs | [fw_patch_table_8800d80_u02.bin](https://gitlab.com/kernel-firmware/linux-firmware/-/raw/8d279b943f1f55a9be0dfbe8df7329e4a233791f/aic/aic8800d80/fw_patch_table_8800d80_u02.bin) | 23,272 | `6fb9284b3d1d6ba88e1495adce7c2da02c0cc8cd0df83a6ca23c2f8a5f0d8a45` |
| `radio-wifi` | AIC8800D80 Wi-Fi image for non-H chip revisions (U02), uploaded to radio address 0x00120000 | [fmacfw_8800d80_u02.bin](https://gitlab.com/kernel-firmware/linux-firmware/-/raw/8d279b943f1f55a9be0dfbe8df7329e4a233791f/aic/aic8800d80/fmacfw_8800d80_u02.bin) | 332,536 | `ea91583a4b0004d8e8e7fb304b49a85df9468ddca42fb52841e37c7bb825de42` |
| `radio-wifi-h` | AIC8800D80 Wi-Fi image for H chip revisions (U02), uploaded to radio address 0x00120000 | [fmacfw_8800d80_h_u02.bin](https://raw.githubusercontent.com/orangepi-xunlong/firmware/dc163b0ed2e0272d9ee31977a0e0a04884f0ae61/aic8800d80/fmacfw_8800d80_h_u02.bin) | 341,260 | `ae8d548df96c132c445f888b91eab5ef03c19991b8bdef4fc12ebfcbf9f953e7` |
| `radio-wifi-bt-combined` | AIC8800D80 combined Wi-Fi and Bluetooth image (U02); not selected by the normal SDIO mode and not loaded | [fmacfwbt_8800d80_u02.bin](https://raw.githubusercontent.com/orangepi-xunlong/firmware/dc163b0ed2e0272d9ee31977a0e0a04884f0ae61/aic8800d80/fmacfwbt_8800d80_u02.bin) | 341,512 | `efd4bf622e6b7a92bd264c64bcb9002a2e293f8941b7fd891ca4dd6915648cb6` |
| `radio-rf-test` | AIC8800D80 RF-test image (U02); not loaded | [lmacfw_rf_8800d80_u02.bin](https://raw.githubusercontent.com/orangepi-xunlong/firmware/dc163b0ed2e0272d9ee31977a0e0a04884f0ae61/aic8800d80/lmacfw_rf_8800d80_u02.bin) | 254,610 | `4e8b1efb5d9bb299aaf950d6a25e3ca71d42e012d42fd3ec3b49759cc64b38b2` |
| `radio-userconfig` | AIC8800D80 user configuration text (power and calibration overrides); not loaded | [aic_userconfig_8800d80.txt](https://raw.githubusercontent.com/orangepi-xunlong/firmware/dc163b0ed2e0272d9ee31977a0e0a04884f0ae61/aic8800d80/aic_userconfig_8800d80.txt) | 2,683 | `995dbb9e4f2e7b19db838291f52be39af9ab673ad51b270c988216ccff1a720e` |
| `radio-firmware-readme` | README of the Orange Pi firmware overlay | [README.md](https://raw.githubusercontent.com/orangepi-xunlong/firmware/dc163b0ed2e0272d9ee31977a0e0a04884f0ae61/README.md) | 39 | `f743cde35d8c5922c3f966c7d0bbeb937de08ec5e1c4610f6f89301263fa46f2` |

## Cache paths and consumers

| Item | Cache path | Used by |
| --- | --- | --- |
| `fixs-brom-hex` | `sources/brom/fixs-brom-blob.hex` | [sources.md](../../docs/sources.md) |
| `fixs-brom` | `sources/brom/fixs-brom.bin` | [watchdog.md](../../docs/watchdog.md) |
| `ns-brom-hex` | `sources/brom/ns-brom-blob.hex` | [video-platform.md](../../docs/video-platform.md) |
| `ns-brom` | `sources/brom/ns-brom.bin` | [usb-platform.md](../../docs/usb-platform.md), [usb-session-takeover.md](../designs/usb-session-takeover.md) |
| `board-secure-rom` | `evidence/rom-copy-20261016-084055/physical-rom.bin` | [check-a733-smp.py](../../tools/check-a733-smp.py), [check-fel-input.py](../../tools/check-fel-input.py), [check-watchdog-configuration.py](../../tools/check-watchdog-configuration.py), [check-watchdog-expiry.py](../../tools/check-watchdog-expiry.py), [watchdog.md](../../docs/watchdog.md), [usb-platform.md](../../docs/usb-platform.md), [video-platform.md](../../docs/video-platform.md), README.md |
| `boot0-sdcard-orangepizero3w` | `sources/board-boot/boot0_sdcard_orangepizero3w.fex` | [prepare-microsd-boot.py](../../tools/prepare-microsd-boot.py), [prepare-ddr.py](../../tools/prepare-ddr.py), no host check (evidence: cold-entry-cache-wrapper (docs/evidence/cold-entry.jsonl)), [boot.md](../../docs/boot.md), [microsd-boot-package.md](../../docs/microsd-boot-package.md), [cold-entry.md](../../docs/cold-entry.md) |
| `boot0-sdcard-orangepizero3w-1800m` | `sources/board-boot/boot0_sdcard_orangepizero3w_1800M.fex` | No repository consumer; reference analysis only |
| `boot0-sdcard` | `sources/board-boot/boot0_sdcard.fex` | No repository consumer; reference analysis only |
| `boot0-sdcard-a733` | `sources/board-boot/boot0_sdcard_a733.fex` | No repository consumer; reference analysis only |
| `boot0-spinor-a733` | `sources/board-boot/boot0_spinor_a733.fex` | No repository consumer; reference analysis only |
| `boot0-ufs-a733` | `sources/board-boot/boot0_ufs_a733.fex` | No repository consumer; reference analysis only |
| `boot0-ufs-orangepizero3w` | `sources/board-boot/boot0_ufs_orangepizero3w.fex` | No repository consumer; reference analysis only |
| `monitor` | `sources/cpu-startup/monitor.fex` | [a733-cpu-start.py](../../checks/a733-cpu-start.py), [cpu-start.md](../../docs/cpu-start.md), a733-smp-supervised.md, [cpu-pmu.md](../../docs/designs/cpu-pmu.md) |
| `scp` | `sources/board-boot/scp.fex` | [gpu-power.md](../../docs/gpu-power.md) |
| `boot-package-cfg` | `sources/board-boot/boot_package.cfg` | [microsd-boot-package.md](../../docs/microsd-boot-package.md) |
| `sys-config` | `sources/board-boot/sys_config-sys_config.fex` | [admission.c](../../boot/a733/stage2/admission.c), [boot-slots.md](../../docs/boot-slots.md) |
| `u-boot-dts` | `sources/gpu-backsolve-20261025/orangepi-build-a95129bf/dts/u-boot-current.dts` | No repository consumer; reference analysis only |
| `dragonsecboot` | `sources/board-boot/dragonsecboot` | [prepare-microsd-boot.py](../../tools/prepare-microsd-boot.py), [microsd-boot-package.md](../../docs/microsd-boot-package.md), [sources.md](../../docs/sources.md) |
| `gpu-firmware` | `sources/gpu/rogue_36.56.104.183_v1.fw` | [gpu.cmake](../../cmake/gpu.cmake), [a733-os.cmake](../../cmake/a733-os.cmake), [gpu.md](../../docs/gpu.md), [gpu-service.md](../../docs/gpu-service.md), gpu-application.md |
| `gpu-firmware-license` | `sources/gpu/LICENSE.powervr` | [gpu.md](../../docs/gpu.md), gpu-display-preparation.md |
| `gpu-firmware-whence` | `sources/gpu/imagination-firmware/WHENCE` | [gpu-service.md](../../docs/gpu-service.md) |
| `npu-libviphal` | `sources/npu/ai-sdk-fc90006d0f6569da2f6726c2d8395877686f5aca/viplite-tina/lib/aarch64-none-linux-gnu/v2.0/libVIPhal.so` | [nbg-rings.md](../../docs/nbg-rings.md) |
| `npu-libnbglinker` | `sources/npu/ai-sdk-fc90006d0f6569da2f6726c2d8395877686f5aca/viplite-tina/lib/aarch64-none-linux-gnu/v2.0/libNBGlinker.so` | no host check (evidence: docs/nbg-loader-trace.md), [nbg-relocation.md](../../docs/nbg-relocation.md), [nbg-conv-loader.md](../../docs/nbg-conv-loader.md) |
| `npu-nbinfo` | `sources/npu/ai-sdk-fc90006d0f6569da2f6726c2d8395877686f5aca/tools/nbinfo` | no host check (evidence: docs/nbg-directory.md), [nbg-directory.md](../../docs/nbg-directory.md), [npu-conformance-references.json](../../tools/npu-conformance-references.json) |
| `npu-sdk-shufflenet-model` | `sources/npu/ai-sdk-fc90006d0f6569da2f6726c2d8395877686f5aca/examples/vpm_run/operator/v3/network_binary.nb` | no host check (evidence: docs/nbg-loader-trace.md), [npu.md](../../docs/npu.md), [nbg-checksum.md](../../docs/nbg-checksum.md), [npu-models.json](../../tools/npu-models.json) |
| `npu-sdk-lenet-model` | `sources/npu/ai-sdk-fc90006d0f6569da2f6726c2d8395877686f5aca/examples/lenet/model/v3/lenet.nb` | [Host replay](../npu-conformance.md#lenet) |
| `npu-sdk-lenet-input` | `sources/npu/ai-sdk-fc90006d0f6569da2f6726c2d8395877686f5aca/examples/lenet/input_data/lenet.dat` | [Host replay](../npu-conformance.md#lenet) |
| `npu-sdk-older-model` | `sources/npu/ai-sdk-fc90006d0f6569da2f6726c2d8395877686f5aca/examples/vpm_run/operator/v2/network_binary.nb` | [nbg-checksum.md](../../docs/nbg-checksum.md) |
| `npu-sdk-model-input` | `sources/npu/ai-sdk-fc90006d0f6569da2f6726c2d8395877686f5aca/examples/vpm_run/operator/input_0.dat` | [npu-conv-input.py](../../tools/npu-conv-input.py), [npu-models.json](../../tools/npu-models.json), [npu-complete-nn.md](../../docs/npu-complete-nn.md) |
| `npu-timvx-model` | `sources/npu/tim-vx-702715d714277376d7ff466b7b72833ff57564c1/samples/nbg_runner_pybind/examples/models/conv2d_relu_maxpool2d_fp32.nbg` | [nbg-checksum.md](../../docs/nbg-checksum.md) |
| `npu-acuity-compiler` | `sources/npu/acuity-download/docker_images_v2.0.x.zip` | [npu-compiler.lock.json](../../tools/npu-compiler.lock.json), [npu-compiler.md](../../docs/npu-compiler.md) |
| `radio-bt-adid` | `sources/radio/firmware/aic8800d80/fw_adid_8800d80_u02.bin` | [aic8800_firmware.c](../../drivers/net/aic8800_firmware.c), [aic8800-firmware.py](../../checks/aic8800-firmware.py), [radio-firmware.md](../../docs/radio-firmware.md) |
| `radio-bt-patch` | `sources/radio/firmware/aic8800d80/fw_patch_8800d80_u02.bin` | [aic8800_firmware.c](../../drivers/net/aic8800_firmware.c), [aic8800-firmware.py](../../checks/aic8800-firmware.py), [radio-firmware.md](../../docs/radio-firmware.md) |
| `radio-bt-patch-table` | `sources/radio/firmware/aic8800d80/fw_patch_table_8800d80_u02.bin` | [aic8800_firmware.c](../../drivers/net/aic8800_firmware.c), [aic8800-firmware.py](../../checks/aic8800-firmware.py), [radio-firmware.md](../../docs/radio-firmware.md) |
| `radio-wifi` | `sources/radio/firmware/aic8800d80/fmacfw_8800d80_u02.bin` | [aic8800_firmware.c](../../drivers/net/aic8800_firmware.c), [aic8800-firmware.py](../../checks/aic8800-firmware.py), [radio-firmware.md](../../docs/radio-firmware.md) |
| `radio-wifi-h` | `sources/radio/firmware/aic8800d80/fmacfw_8800d80_h_u02.bin` | [aic8800_firmware.c](../../drivers/net/aic8800_firmware.c), [aic8800-firmware.py](../../checks/aic8800-firmware.py), [radio-firmware.md](../../docs/radio-firmware.md) |
| `radio-wifi-bt-combined` | `sources/radio/firmware/aic8800d80/fmacfwbt_8800d80_u02.bin` | [radio.md](../../docs/radio.md) |
| `radio-rf-test` | `sources/radio/firmware/aic8800d80/lmacfw_rf_8800d80_u02.bin` | [radio.md](../../docs/radio.md) |
| `radio-userconfig` | `sources/radio/firmware/aic8800d80/aic_userconfig_8800d80.txt` | [radio.md](../../docs/radio.md) |
| `radio-firmware-readme` | `sources/radio/firmware/README.md` | [radio.md](../../docs/radio.md) |

## Licenses

Two vendor licenses restrict how SunstoneOS may use these files.

- **GPU firmware.** [LICENSE.powervr](https://gitlab.freedesktop.org/imagination/linux-firmware/-/raw/8a58f81883f7be458daa34e418cc4079f995b279/LICENSE.powervr),
  pinned as `gpu-firmware-license`, permits redistribution of the firmware in
  unmodified binary form when the distribution reproduces the copyright notice
  and disclaimer. Line 14 forbids reverse engineering, decompilation, and
  disassembly, so the firmware code is never analyzed. Every image embedding
  the GPU firmware is distributed with `LICENSE.powervr`.
- **NPU compiler.** The Vivante End User License Agreement inside the compiler
  image grants permission to possess and use the software while forbidding
  disassembly, decompilation, and reverse engineering. SunstoneOS runs the
  compiler on the host to produce models and takes model-format facts from the
  compiled files, the AI SDK inspector's debug information, and the
  MIT-licensed TIM-VX sources. [tools/npu-compiler.lock.json](../../tools/npu-compiler.lock.json)
  lists the license paths inside the container image.

The TIM-VX model `npu-timvx-model` is covered by the
[TIM-VX repository's MIT license](https://github.com/VeriSilicon/TIM-VX/blob/702715d714277376d7ff466b7b72833ff57564c1/LICENSE).

## Sources pinned elsewhere

[sources.lock.json](../../sources.lock.json) pins source archives, single source
files, and manuals, and `tools/fetch-sources.py` fetches them. That lock file
covers the board kernel, U-Boot, Trusted Firmware-A, the FEL tools, the A733
user manual and datasheet, the board schematic and manual, and the Arm
reference manuals. Component manifests such as `drivers/rtc/sources.json` and
`docs/typec-pd-sources.json` pin source files adapted by one component.
[docs/sources.md](../sources.md) describes how each source is used.
