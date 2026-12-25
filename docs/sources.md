# Reference sources

Every third-party source, firmware image, and hardware manual used by
SunstoneOS is pinned to an exact revision and SHA-256 digest before any build
consumes it. Source files serve as implementation references or source-built
libraries. Physical support on the Orange Pi Zero 3W board requires separate
board qualification evidence.

## Pinned sources and manuals

| Source | Inspected revision or document | Purpose |
| --- | --- | --- |
| [Board kernel](https://github.com/orangepi-xunlong/linux-orangepi/tree/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f) | `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f` | Board wiring descriptions and Allwinner A733 driver references |
| [Board bootloader](https://github.com/orangepi-xunlong/u-boot-orangepi/tree/b791be842935b27268ae3d00e943a9075495f30a) | `b791be842935b27268ae3d00e943a9075495f30a` | Boot package and application handoff reference |
| [FreeRTOS kernel](https://github.com/FreeRTOS/FreeRTOS-Kernel/tree/97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2) | `97f50c0ecf5b3f68aa9d1c1fb27f4ad707ddb5c2` | AArch64 interrupt port and symmetric multiprocessing (SMP) scheduler, adapted from the Cortex-R82 non-MPU port |
| [Newlib source release](https://sourceware.org/pub/newlib/newlib-4.5.0.20241231.tar.gz) | `4.5.0.20241231`, archive hash in `sources.lock.json` | C standard library built for SMP with dynamic reentrancy, explicit syscall state, and retargetable locks (see [runtime evidence](smp-runtime.md)) |
| [lwIP](https://codeload.github.com/lwip-tcpip/lwip/tar.gz/af676ca4fc19cdd4f2950a0ec3c8c2828ee7ef75) | `af676ca4fc19cdd4f2950a0ec3c8c2828ee7ef75` (`2.2.2 development`), archive hash in `sources.lock.json`, BSD-3-Clause | Native IPv4, ARP, ICMP, DHCP, DNS, UDP, and TCP/BBR network stack running inside the FreeRTOS network owner task (see [network stack](designs/network-stack.md)) |
| [MicroPython](https://codeload.github.com/micropython/micropython/tar.gz/refs/tags/v1.29.0) | `v1.29.0` (`0fd6c573ea815774668bbb16b8e197c8822368b2`), archive and file hashes in `sources.lock.json`, MIT | Bytecode compiler, interpreter, garbage collector, and interactive shell in the board's core 0 Python service |
| [FEL tools](https://github.com/linux-sunxi/sunxi-tools/tree/b92f4ed3115a520e3ec406697d268239e3f29488) | `b92f4ed3115a520e3ec406697d268239e3f29488` | Host USB recovery protocol (`sunxi-fel`) and tested local A733 patches |
| [TinyUSB](https://github.com/hathach/tinyusb/tree/d668b0abb7219b9ce324fa88d46604bb9e869973) | `d668b0abb7219b9ce324fa88d46604bb9e869973` | USB device stack and sunxi MUSB controller driver adapted for the A733 |
| [A733 datasheet](https://dl.radxa.com/cubie/a7a/docs/hw/datasheet/A733_Datasheet_V0.93.pdf) | Version 0.93 | Hardware inventory and documented electrical and clock limits |
| [Board schematic and position drawing](https://drive.google.com/drive/folders/199S7SkbqVDjMpPT7tkcbBX6kmbfnz94r) | V1.2, PDF hashes in `sources.lock.json` | Physical recovery pads, connector routing, and component references |
| [Board user manual](https://drive.google.com/file/d/1R1MC9erKTztd87GvJ_UFE132x6KgPATe/view) | V1.0, PDF hash in `sources.lock.json` | Recovery-pad photograph, power-on procedure, and advertised interfaces |
| [PowerVR](https://docs.mesa3d.org/drivers/powervr.html) | Documentation inspected 2026-10-16 | Open GPU driver architecture for PowerVR Rogue cores. Board software selects BVNC 36.56.104.183, which matches the board-read GPU identity ([GPU status](status/gpu.md)) |
| [Mesa](https://gitlab.freedesktop.org/mesa/mesa/-/tree/86c7176d2dd0065555521bf8c61f208bf53c75d6) | `86c7176d2dd0065555521bf8c61f208bf53c75d6`, archive hash in `sources.lock.json` (`gpu-compute-programs-mesa`), MIT (`docs/license.rst` and per-file SPDX tags in `src/imagination`, `src/compiler`, `src/util`, `src/gallium/drivers/llvmpipe`, `src/egl`, `src/drm-shim`) | Built from the pinned archive for host tools (the shader compiler `tools/gpu-program-compile.py`, the `llvmpipe` reference renderer `tools/gpu-conformance.py`, and the PowerVR Vulkan driver on Mesa's DRM shim `tools/gpu-vulkan.py`) and for the optional native Vulkan graphics service ([GPU status](status/gpu.md)). No Mesa source file is copied into the repository |
| [OpenSSL](https://github.com/openssl/openssl/releases/tag/openssl-3.5.9) | 3.5.9 long-term-support release, archive hash in `sources.lock.json`, Apache-2.0 | Minimal static `libcrypto` for Wi-Fi station Simultaneous Authentication of Equals (SAE) and, in SAE images, all Robust Security Network (RSN) cryptography (see [radio security](radio-security.md#openssl-supplies-the-elliptic-curve-arithmetic)) |
| [Monocypher](https://monocypher.org/download/monocypher-4.0.2.tar.gz) | 4.0.2, archive and file hashes in `sources.lock.json`, BSD-2-Clause (dual-licensed with CC0-1.0) | X25519, Ed25519 with SHA-512, ChaCha20, and Poly1305 for [the SSH server](designs/ssh.md), compiled from the pinned source to run in the SSH service task |
| [libcrux ML-KEM-768](https://cdn.openbsd.org/pub/OpenBSD/OpenSSH/portable/openssh-10.2p1.tar.gz) | `libcrux_mlkem768_sha3.h` from OpenSSH 10.2p1 (archive SHA-256 `ccc42c0419937959263fa1dbd16dafc18c56b984c03562d2937ce56a60f798b2`), extracted by OpenSSH from libcrux revision `84c5d87b3092c59294345aa269ceefe0eb97cc35`, file SHA-256 `c567fa102ccf59ddda657b2bb328b73ff98d0071fcea382b3a997ae430ed7bf9`, MIT (parts MIT or Apache-2.0, SunstoneOS takes MIT) | Post-quantum ML-KEM-768 encapsulation for the SSH server's `mlkem768x25519-sha256` key exchange ([the SSH design](designs/ssh.md)), copied unchanged into `third_party/libcrux-mlkem768` with its license |
| [OV5640 driver](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/drivers/media/i2c/ov5640.c) | `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f` | Camera sensor programming reference. Native control and complete register-image comparison are in [camera.md](camera.md) |
| [wireless-regdb](https://www.kernel.org/pub/software/network/wireless-regdb/wireless-regdb-2026.05.30.tar.xz) | `2026.05.30`, archive and file hash in `sources.lock.json`, ISC | Binary wireless regulatory database `regulatory.db`, from which `tools/regdomain_table.py` generates `apps/os/regdomain-table.h` |

## Source verification and cache layout

Download identities and archive hashes live in [sources.lock.json](../sources.lock.json).
`tools/fetch-sources.py` downloads each archive to a per-process temporary name
and keeps it only when its SHA-256 matches the lock file. It extracts each
archive into a temporary sibling directory, moves the complete tree into place,
and writes a `<directory>.sha256` stamp holding the archive digest. If a tree
lacks a matching stamp (for example after an interrupted extraction), the tool
moves it aside to `<directory>.unverified-<pid>` and replaces it.

For sources compiled directly into the OS (including `freertos`, `tinyusb`,
`micropython`, `monocypher`, `bluetooth-tinycrypt`, and `esp-serial-flasher`),
the lock file also lists a `files` SHA-256 digest for every `.c`, `.h`, and
`.S` file the build can compile. For FreeRTOS, that covers the top-level kernel
files, `include`, `portable/MemMang`, and the `ARM_AARCH64_SRE` and `ARM_CR82`
ports. For TinyUSB, it covers everything under `src`. Both `tools/fetch-sources.py`
and the central CMake configuration refuse a tree whose listed files differ.
Regenerate those digest lists from the new archive whenever a pin changes.

The `board-dragonsecboot` entry pins the vendor boot-package packer as an
optional cross-check. `tools/prepare-microsd-boot.py` packs images with the
repository's own `tools/toc_package.py` by default and runs `dragonsecboot`
only when passed `--packer`. The script carries its own copy of the digest.
[The packaging guide](microsd-boot-package.md) describes the byte-level
comparison between the two packers.

## Subsystem source provenance

Each subsystem keeps its detailed register provenance and license manifest
beside its driver or design record.

- **Type-C Power Delivery (PD) and DisplayPort.** The
  [Type-C PD and DisplayPort adaptation](typec.md#bounded-pd-and-displayport-profile)
  uses source-available board Linux FUSB302/TCPM, PD definitions, and
  DisplayPort references at `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`. The
  combined native FreeRTOS adaptation is GPL-2.0-only, with pins and notices in
  `docs/typec-pd-sources.json` and `docs/typec-pd-GPL-2.0.txt`. No Linux
  runtime or opaque PD firmware is loaded. Its bounded PD 2.0 source profile
  offers fixed 5 V at 500 mA and DisplayPort pin assignments C and E without
  increasing the independently qualified power budget. Host token checks cover
  freshness, concurrent validation, and Hot Plug Detect (HPD) event sequences.
  Physical negotiation, electrical operation, and scheduling latency remain
  unqualified.
- **Upstream Linux device tree.** The inspected upstream Linux Allwinner
  device-tree directory at `2f2f7eeef8b0a1a9b9ca998231419873ccae8d4e` contains
  no A733 entry. Upstream support is therefore tracked per component rather
  than assumed for the board.
- **Mimus speech recognizer.** The external mimus engine provides a portable
  C++ backend and deterministic host comparisons. Its board adapters handle
  thread identity, allocation, storage, scheduling, and hardware access. The
  local port revision is recorded in [apps/mimus/source.json](../apps/mimus/source.json),
  and `tools/prepare-mimus.py` records model provenance and body preservation
  in each input manifest.
- **Board wiring.** The [board wiring record](board-wiring.md) identifies the
  relevant schematic sheets and manual pages. Documented wiring is tracked
  separately from physical component population and board qualification.
- **DMA and memory coherence.** The [DMA reference record](dma.md) pins the
  inspected board-kernel driver hash and distinguishes data addressing from
  unresolved wider descriptor addressing. The [native DMA memory record](dma-memory.md)
  identifies the cache-maintenance and translation references used by the EL1
  adapter.
- **Security engines.** The [security-engine inventory](security-engines.md)
  identifies the pinned A733 Crypto Engine (CE) v5 kernel and U-Boot
  references. Native SHA-256 and AES execution runs from repository source. The
  CE owner loads no opaque CE firmware or Linux crypto library.
- **Video codecs.** The H.264 application adapts open-source Linux Cedrus
  control and uses pinned H6-CedarC source references, with licenses and hashes
  in its source manifest. A733 CedarC libraries provide instruction references
  on the host only and are never loaded into FreeRTOS. FFmpeg 8.0.1
  (`7:8.0.1-3ubuntu2`) supplies the open-source host pixel oracle for JPEG and
  video verification and is never linked into SunstoneOS.
- **CPU continuation and GIC-600.** The [CPU continuation driver](cpu-continue.md)
  follows the BSD-3-Clause Arm Trusted Firmware-A (TF-A) GIC-600 redistributor
  power protocol, pinned as `cpu-continue-gic600-power` in `sources.lock.json`.
  Repository source executes the bounded sequence without any runtime firmware
  blob. Eight-core startup, redistributor power-up, and coherent workloads are
  board-demonstrated in [CPU status](status/cpu.md).
- **Real-Time Clock (RTC).** The RTC driver (`drivers/rtc/a733_rtc.c`) adapts
  the pinned board kernel's GPL-2.0-or-later SoC RTC calendar and alarm
  operations and crystal-control sequences. Its [source manifest](../drivers/rtc/sources.json)
  records the exact inputs. Repository source runs under FreeRTOS with no RTC
  firmware blob or Linux runtime.
- **PCIe, SPI, PWM, and ADC.** The PCIe service (`apps/os/pcie.c`) uses the
  pinned board kernel and U-Boot as register and sequence references and runs
  repository controller and PHY source under FreeRTOS. The SPI driver
  (`drivers/spi/`) uses board-kernel and U-Boot references plus the AXP8191
  BLDO1 voltage table from pinned U-Boot. The [PWM driver](pwm.md) adapts
  pinned U-Boot PWM register semantics with GPL notices preserved. The
  [GPADC service](../apps/os/adc.c) uses the A733 manual and pinned U-Boot
  conversion flags, and [LRADC references](../drivers/adc/lradc-sources.json)
  record the retired low-resolution input references. None of these services
  loads a firmware blob.
- **NPU model format and runtime.** The [NPU reference record](npu.md) pins the
  VIPLite driver, AI SDK, and TIM-VX parser and records binary-analysis
  provenance. Companion records cover [address relocation](nbg-relocation.md),
  [loader trace](nbg-loader-trace.md), [native container decoding](nbg-model.md),
  [native command assembly](nbg-assembly.md), [checksums](nbg-checksum.md),
  [descriptor compatibility](npu.md#descriptor-field-compatibility-is-a-research-result),
  [ring validation](nbg-rings.md), [host compiler provenance](npu-compiler.md),
  [directory layout](nbg-directory.md), [convolution loading](nbg-conv-loader.md),
  [NPU MMU tables](npu-mmu.md), [controller sequences](npu-controller.md),
  [generic-timer and cache helpers](npu-native.md), and the
  [NPU service](npu-service.md).
- **GPU firmware and host driver.** The [GPU firmware record](gpu.md) pins the
  board driver's BVNC (`36.56.104.183`), matching published MIPS firmware,
  source hashes, native staging, and runtime controls. The firmware and its
  license are pinned in `sources.lock.json` and `docs/vendor-firmware/sources.json`,
  and MIT notices on adapted driver source are preserved.
- **Boot ROM and boot0.** The board-specific `boot0` binary comes from
  `orangepi-xunlong/orangepi-build` at revision
  `a95129bf30ea11886cc35f08ebb3e69695a26656`. Its header specifies a
  245,760-byte image loaded at `0x47000`. Selected power, clock, interconnect,
  and DDR training routines execute through the [RAM wrapper](boot.md) on FEL
  boots, and autonomous microSD boots execute `boot0` behind the recovery gate
  ([card boot](designs/card-boot.md)). The forced-FEL ROM entry was first
  inspected in the [A733 ROM dump](https://github.com/smaeul/sunxi-blobs/blob/42aabf4f2c93158a0cd88a000f9af56ce024882a/sun60iw2p1/fixs-brom/blob.hex).
  The [physical ROM capture](watchdog.md) identifies a slightly different
  silicon revision on the attached board with matching forced-entry words and a
  relocated FEL dispatcher, so board recovery analysis uses the captured image.
  The [Cortex-A55 technical reference manual](https://documentation-service.arm.com/static/5e7e1405b471823cb9de57ae)
  documents the reset vector and execution-state controls.

## Binary dependencies and replacement order

Every binary dependency is documented with its origin, version, hash, execution
location, source availability, compatibility limits, and license status before
replacement is considered. Tracking issues assign boot dependencies to
[issue 1](https://github.com/pedapudi/sunstoneos/issues/1), platform sources and
reference binaries to [issue 2](https://github.com/pedapudi/sunstoneos/issues/2),
radio dependencies to [issue 5](https://github.com/pedapudi/sunstoneos/issues/5),
GPU dependencies to [issue 8](https://github.com/pedapudi/sunstoneos/issues/8),
and NPU tools to [issue 9](https://github.com/pedapudi/sunstoneos/issues/9).
[Issue 11](https://github.com/pedapudi/sunstoneos/issues/11) tracks the
final-image dependency inventory and open documentation items.

The native OS builds FreeRTOS, TinyUSB, Newlib, lwIP, MicroPython, Monocypher,
and selected `wpa_supplicant` security code from pinned sources as required by
each image. Images with Wi-Fi station SAE also link a minimal OpenSSL
`libcrypto` built from the pinned release whose archive SHA-256 matches the
published digest. Linux drivers serve only as source references and never run
on the board.

The native Bluetooth stack reuses Zephyr's open-source BR/EDR secure pairing
and RAM link-key policy inside the FreeRTOS Host Controller Interface (HCI)
owner. [The source manifest](../drivers/bluetooth/security-source.json) pins
commit `64e98eb5278d790f3b3e5279ca8b39b45097bbc0`, individual file hashes, and
the Apache-2.0 license. The build compiles the adapted policy into the native
image without running a Zephyr kernel. Controller firmware on the radio chip
remains a separate opaque dependency. Bluetooth LE and Classic profiles are
board-qualified against emulated peers, while physical headset interoperability
remains open ([radio status](status/radio.md)).

The following opaque dependencies serve distinct roles on the host or board.

| Dependency | Current use | Documentation and remaining gap |
| --- | --- | --- |
| CedarC runtime libraries | Host-only instruction references for JPEG register, table, and layout analysis. Never loaded by FreeRTOS | [Codec sources](video-codecs.md) pin the published package and library hashes. Source-availability and redistribution assessments remain open, and cached notices are preserved |
| Board boot0 | Selected power, clock, interconnect, and DDR-training routines execute during FEL RAM bring-up, and autonomous card boot runs boot0 behind the recovery gate | [Boot record](boot.md), [card boot](designs/card-boot.md), and `sources.lock.json` identify the exact binary, reviewed entry points, and board observations. A separate license assessment is not recorded |
| PowerVR firmware | Native GPU loader stages and runs the firmware on the GPU's internal MIPS processor for raw compute, recorded-frame replay, and offscreen Vulkan graphics | [GPU record](gpu.md) and [GPU status](status/gpu.md) pin hardware selection, firmware ABI, hash, license (`LICENSE.powervr`), and board results. Continuous display presentation and open-source firmware replacement remain open |
| AIC8800D80 firmware | Native SDIO loader uploads Wi-Fi code and Bluetooth data, patches, and configuration on the board. Wi-Fi association, IPv4/TCP/UDP traffic, and Bluetooth LE/Classic profiles run on the board | [Firmware record](radio-firmware.md) specifies revision selection, lengths, hashes, and protocol. [Radio provenance](radio.md) records unresolved redistribution terms, and [radio status](status/radio.md) tracks remaining WPA3 SAE and physical headset gaps |
| ACUITY/Vivante tools | Host x86-64 compiler and simulator container generates and inspects compiled NPU models. Never runs inside FreeRTOS | [Compiler record](npu-compiler.md) and `tools/npu-compiler.lock.json` retain package identities, versions, and license locations |
| NPU SDK binaries | Host-only analysis and isolated instruction comparisons establish model-loading behavior. Native C decoding and assembly run on the board | [NPU record](npu.md) and [NPU status](status/npu.md) identify the inspected libraries and board-verified profiles. General compatibility across untested operators and runtime transpose generation remain incomplete |

GPU and radio firmware images are embedded as immutable memory spans, so their
loaders require no runtime filesystem. Public availability of a binary artifact
establishes neither hardware compatibility nor redistribution rights.

SunstoneOS reuses open-source drivers and libraries by adapting their OS
interfaces to FreeRTOS. An open-source host driver and the firmware blob it
loads are evaluated independently for source availability and licensing.
Investigating open replacements for remaining opaque firmware waits until
complete hardware functionality and performance tuning are finished, retaining
working vendor binaries as comparison references. A source-available component
is replaced only for a demonstrated incompatibility or unmet requirement. The
native NPU compiler investigation is tracked in
[issue 12](https://github.com/pedapudi/sunstoneos/issues/12).

## Local compatibility patches

- **FreeRTOS patch.** Adds the missing `memset` declaration and uses 64-bit
  operands for AArch64 system-register reads. It applies only to the generated
  build copy of `port.c`, preserving the downloaded source and its MIT license
  notice.
- **FEL A733 SRAM patch.** Applies the `soc_info.c` change from
  [proposal 223](https://github.com/linux-sunxi/sunxi-tools/pull/223), head
  `5d996736a41f975245bd6a22d8d4c3cf044fb38a`.
- **FEL status-validation patch.** Applies [proposal 259](https://github.com/linux-sunxi/sunxi-tools/pull/259),
  head `a90b1b712800068c55e0519368b6a405e0073e9e`.
- **FEL execute-argument patch.** Fixes a command-line parser bug so `exe`
  consumes only its command and address, leaving following commands intact.
- **FEL bounded-receive patch.** Caps each USB receive at 512 KiB while
  preserving short-response boundaries, resolving full-speed timeout failures
  during large model readbacks ([application evidence](mimus.md)).

The four FEL patches retain `sunxi-tools`'s GPL licensing and touch separate
hunks. `tools/build-sunxi-fel.py` applies all four to produce the patched
`sunxi-fel` binary required by the `FEL_HASH` constants in
`tools/check-a733-smp.py` and related checks.

The EL3 monitor's interrupt grouping follows the
[Trusted Firmware-A interrupt controller API](https://trustedfirmware-a.readthedocs.io/en/latest/components/platform-interrupt-controller-API.html),
assigning Group 0 to EL3 and nonsecure Group 1 to EL1. The
[Arm GIC architecture specification](https://documentation-service.arm.com/static/67eaa4d098aa3c3b6eea7351)
defines the nonsecure priority view and system-register interface. The monitor
implementation is local repository code with board evidence in
[a733-kernel.md](a733-kernel.md).

The TinyUSB patches retain the downloaded source and MIT notices while adding
A733 register and clock definitions, AArch64 register widths, task polling,
control-transfer completion handling, and zero-length IN submission. Clock and
PHY setup follows the pinned board bootloader's `clock_sun60iw2.c`,
`board_sun60iw2.c`, and USB register definitions. [USB implementation and evidence](usb.md)
distinguishes tested modes from open controller modes.

The optional [C++ runtime](runtime.md) uses static libraries and headers from
the [AArch64 bare-metal distribution](https://developer.arm.com/-/media/Files/downloads/gnu/14.3.rel1/binrel/arm-gnu-toolchain-14.3.rel1-x86_64-aarch64-none-elf.tar.xz),
release `14.3.rel1`, whose SHA-256 matches the publisher's companion checksum
and is pinned in `sources.lock.json`. Project sources still compile with Clang
21. Downloaded toolchain files stay outside tracked source and retain their
library license notices and GCC runtime library exception.
