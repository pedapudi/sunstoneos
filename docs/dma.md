# DMA controller implementation and qualification requirements

**Status** — Direct Memory Access controller 0 (DMA0) startup, descriptor encoding, interrupt-driven ownership and the RAM-copy and Inter-IC Sound controller 0 (I2S0) paths are implemented and host-tested. Board runs on ports 3-1 and 3-3 cover I2S0 cyclic loopback, RAM copies (full-page and unaligned-offset) and high physical data addresses ([status](status/memory-dma.md#dma)). DMA1 remains unimplemented.

A DMA controller copies bytes between RAM and peripheral First-In First-Out (FIFO) buffers without moving data through CPU registers. Because DMA0 is non-coherent with CPU caches on the Allwinner A733, the OS cleans CPU data caches before a DMA read and invalidates them after a DMA write. Before running new physical DMA experiments, ensure the independent watchdog and boot-ROM (FEL) recovery path are qualified ([recovery requirements](watchdog.md)).

<a id="controller-ownership-and-completion"></a>

## Architecture and EL3-to-EL1 handoff

DMA0 sits at `0x04601000` (size `0x2000`) and delivers interrupts on Generic Interrupt Controller (GIC) Shared Peripheral Interrupt (SPI) 111, interrupt ID (INTID) 143.

1. **Secure EL3 startup (`apps/os/dma-open.c`).** Before Exception Level 1 (EL1) starts, Secure Exception Level 3 (EL3) confirms that the E902 management core is held in reset, disables and clears INTID 143, resets DMA0 for 20 µs, opens its bus and memory-bus (MBUS) gates and confirms all 16 channels are quiet. It writes and reads back `0xffff` in `DMA_SEC_REG` (`+0x20`) so every channel can access Non-secure memory, sets `AUTO_GATE` to 4, routes all 16 channels to the CPU (`CPU_ROUTE = 0xffff`, `MCU_ROUTE = 0`) and enables idle audio phase-locked loop (PLL) gates.
2. **Core-0 EL1 owner (`apps/os/dma.c`, `apps/os/audio.c`, `apps/os/dma-internal.h`).** One core-0 FreeRTOS task owns both channel 0 (I2S0 capture or playback) and channel 1 (RAM copies up to 4,096 bytes). Until the first audio or copy open, EL1 touches neither DMA0 nor its clock lease. On first use, `os_dma0_ensure()` validates memory-mapped I/O (MMIO) and buffer translations once with `a733_mapping_check`, checks the EL3 GIC route (level-sensitive, core 0, stored priority `0xd8`), leases `A733_CLOCK_DMA0` with its fabric parents (`a733_dma_parents_valid` in `drivers/dma/a733_dma.c`) and verifies the EL3-adopted state under `A733_PLATFORM_REGISTER_LOCK`.
3. **Steady-state operation and fault containment.** Active transfers access private channel registers directly without per-access address translation or the global register lock. `os_dma0_irq` masks INTID 143 and wakes the owner task, which handles pending bits, performs cache maintenance and rearms INTID 143 only while a channel is active. On any fault or timeout, the owner runs the vendor terminate sequence (mask interrupt, pause, disable, resume, poll idle and clear pending bits, restore `DESCRIPTOR`), notifies `os_audio_on_dma_fault`, masks and retires INTID 143, releases or retains the clock lease depending on whether adopted state verified cleanly, marks `OS_SERVICE_DMA` absent and lets the rest of the OS continue.

## Hardware facts and address limits

The pinned [board kernel DMA driver](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/dma/sunxi-dma.c) (SHA-256 `d60e6598835ddf16b1f2374f746abd82da507dfefeb16edade9a0f7021b3d3bb`) defines the A733 controller as `dma-v106`, with per-channel interrupt registers and 35-bit data addressing. The pinned [device tree](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/arch/arm64/boot/dts/allwinner/sun60iw2p1.dtsi) exposes DMA0 with 16 channels and 64 request IDs. The [A733 datasheet](https://dl.radxa.com/cubie/a7a/docs/hw/datasheet/A733_Datasheet_V0.93.pdf) (section 3.9.4) and A733 User Manual V1.00 confirm two 16-channel controllers. Linux sources inform hardware definitions only and are never a runtime dependency.

| DMA0 resource | Reference value or behavior |
| --- | --- |
| Register window | `0x04601000`, size `0x2000` |
| Interrupt | SPI 111, GIC INTID 143 |
| Channel block | Controller base plus `0x100 + channel * 0x40` |
| Channel enable, pause, descriptor | Channel offsets `0x00`, `0x04`, `0x08` |
| Channel interrupt enable and pending | Channel offsets `0x34`, `0x38` (pending bits clear on write-one) |
| Controller busy bitmap | Controller offset `0x30` |
| CPU and always-on processor routes | Controller offsets `0x34`, `0x38` (Linux policy partitions 0–7 CPU, 8–15 always-on) |
| Access widths and burst lengths | Widths 1, 2, 4 bytes and bursts 1, 4, 8, 16 accesses |

Data address bits 34:32 sit in descriptor parameter bits 13:11 (source) and 17:15 (destination), allowing data addresses below `A733_DMA0_DATA_LIMIT` (2^35). Linked descriptor addresses must end at or below `A733_DMA0_DESCRIPTOR_LIMIT` (`0xfffff800`), the end-of-chain link marker. The pinned kernel's scatter/gather path encodes upper descriptor bits in the low two link bits while its memory-copy path omits them, and the pinned [bootloader header](https://github.com/orangepi-xunlong/u-boot-orangepi/blob/b791be842935b27268ae3d00e943a9075495f30a/arch/arm/include/asm/arch-sunxi/dma.h) defines a descriptor-high register at channel offset `0x3c` that the bootloader never programs. Until descriptor addressing above `0xfffff800` is verified on hardware, descriptors remain below that limit ([DMA address widths](dma-address-width.md)).

## Descriptor encoder contract

The pure encoder ([drivers/dma/a733_dma.c](../drivers/dma/a733_dma.c), [include/a733_dma.h](../include/a733_dma.h)) performs no MMIO, allocation or cache operations. Callers pass explicit DMA bus addresses, a 64-byte-aligned descriptor array and its matching bus address. Both `a733_dma_build()` (finite chains) and `a733_dma_build_cyclic()` (cyclic rings of two or more equal-size segments sharing one FIFO endpoint) validate every input before modifying any output byte, leaving output untouched on refusal.

| Byte offset | Descriptor field |
| --- | --- |
| 0 | Source and destination request ID (0 = incrementing memory, 1–63 = fixed FIFO), width, burst and address mode |
| 4 | Source address bits 31:0 |
| 8 | Destination address bits 31:0 |
| 12 | Transfer length in bytes (1 to 2^25 - 1, manual section 13.1.4.2) |
| 16 | Wait parameter 8 and upper data address bits 34:32 (source bits 13:11, destination bits 17:15) |
| 20 | Next descriptor bus address, or `0xfffff800` for the final finite slot (first slot for cyclic) |
| 24–63 | Zero padding so each descriptor occupies one 64-byte cache line |

Validation requires lengths to be multiples of both endpoint widths, addresses aligned to endpoint widths, data ranges below 2^35 and linked descriptors below `0xfffff800`. It rejects FIFO-to-FIFO segments, overlaps between descriptors and data or segment metadata, overlapping memory destinations and any memory destination overlapping a source. Read-only sources and fixed FIFO ports may repeat, but a fixed port cannot overlap a memory range. Because the encoder compares bus addresses only, the owning service remains responsible for physical mapping validation, cache maintenance, IOMMU setup and channel drain.

## Application RAM-copy API

An application can assign channel-1 RAM copies to main or one worker task through [include/sunstone_dma.h](../include/sunstone_dma.h). The first task that opens the service owns the two reserved 4,096-byte pages (`source` and `destination`) through retirement and must stay alive until `ss_dma_retire()` or OS stop. Every call returns `1` on success, `0` while pending (wait with `ss_dma_wait_until()` and retry with identical arguments) or `-1` on refusal or failure. Keep both pages untouched from `ss_dma_submit()` until `ss_dma_complete()` returns `1`.

```c
struct ss_dma_buffers buf;
int r;
while ((r = ss_dma_open(&buf)) == 0) {
    if (ss_dma_wait_until(UINT64_MAX) != 1) return -1;
}
if (r < 0) return -1;

/* Fill buf.source and submit a 1,025-byte slice from offset 77 to offset 157. */
while ((r = ss_dma_submit(77, 157, 1025)) == 0) ss_dma_wait_until(UINT64_MAX);
if (r < 0) return -1;
while ((r = ss_dma_complete()) == 0) ss_dma_wait_until(UINT64_MAX);
if (r < 0) return -1;

/* Inspect buf.destination, then reap before reusing the pages. */
while ((r = ss_dma_reap()) == 0) ss_dma_wait_until(UINT64_MAX);
while ((r = ss_dma_close()) == 0) ss_dma_wait_until(UINT64_MAX);
while ((r = ss_dma_retire()) == 0) ss_dma_wait_until(UINT64_MAX);
```

`ss_dma_submit(src_offset, dst_offset, bytes)` selects the widest access width (4, 2 or 1 byte) dividing both offsets and `bytes`, with burst 8 and request 0. Cache maintenance operates on 64-byte lines. Before submission the owner cleans the source lines and cleans and invalidates the destination lines (preserving untouched dirty margins in partial first and last lines), and after completion it invalidates the destination lines. `ss_dma_owner_stats()` reads advisory atomic wait and interrupt counters without device I/O.

## DMA1 request routing remains unresolved

A733 User Manual V1.00 (section 13.1.6) places DMA1 at `0x04024000` with the same per-channel layout as DMA0, Non-secure INTID 145, Secure INTID 146, Clock Control Unit (CCU) bus gate/reset `0x0200270c` (gate bit 0, reset-release bit 16), MBUS gate `0x020025e4` bit 3, channel security at `+0x20` and CPU/CPUS interrupt routes at `+0x34`/`+0x38`. The pinned Linux CCU driver confirms those gate registers, while the manual identifies Advanced High-performance Bus (AHB) as the working clock.

Three unresolved hardware conflicts block executable DMA1 support.

- **Unproven DRAM request ID.** Manual section 13.1.1 places one controller in the CPUX domain and the other in the CPUS domain. Table 13-2 (section 13.1.4.1) defines CPUX requests (SRAM = 0, DRAM = 1) and does not cover CPUS. The pinned Linux device tree exposes only DMA0 and uses `DRQ_SDRAM = 0` for memory copies. No published primary source establishes the DMA1 DRAM request ID.
- **Conflicting security register documentation.** Manual section 13.1.4.4 states that DMAC access is Secure-only under TrustZone with Secure channel defaults, conflicting with the Non-secure reset bits in section 13.1.7.1. Neither authorizes a Non-secure EL1 read of `+0x20`.
- **Remote ownership.** Physical admission must exclude and drain every remote processor (such as E902) and verify firewall access before enabling DMA1. An idle busy bitmap cannot prove exclusive ownership.

Cached primary sources for the DMA1 audit under `~/.cache/sunstoneos/` (also recorded in `sources/dma-platform/manifest.json` and `sources.lock.json`) are listed below.

| Source | Pin and local cache |
| --- | --- |
| A733 User Manual V1.00, sections 13.1.1, 13.1.4.1, 13.1.6–7, 4.1.6.84, 4.1.6.86 | `sources.lock.json:a733-user-manual-1.00`, SHA-256 `cdd77e5779d3c69d41b5f237f3db3db51c67fdf0f3aca9a2eedc77d9420f248d`; `sources/camera-research/A733_User_Manual_V1.00.pdf` |
| Linux DMA driver | Revision `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`, SHA-256 `d60e6598835ddf16b1f2374f746abd82da507dfefeb16edade9a0f7021b3d3bb`; `sources/dma-platform/sunxi-dma.c` |
| Linux device tree | Same revision, SHA-256 `1c7313f655bdc4d018201664adcb1fa1d100280388b8975e193ebbfc6ad4ddfa`; `sources/dma-platform/sun60iw2p1.dtsi` |
| Linux CCU driver | Same revision, SHA-256 `1d32bb8555f8ff205d35210f638f9d42cc28aa9295c46963aa1c810d47b06d77`; `sources/dma-platform/ccu-sun60iw2.c` |

## Host checks and standalone encoder build

Host checks run under AddressSanitizer and UndefinedBehaviorSanitizer against modeled hardware registers.

- [checks/os-dma-open.py](../checks/os-dma-open.py) checks EL3 startup, E902 exclusion, security writes, reset hold and restore.
- [checks/dma-audio-owner.py](../checks/dma-audio-owner.py) exercises the combined DMA0 and I2S0 owner (`apps/os/dma.c`, `apps/os/audio.c`, `drivers/dma/a733_dma.c`).
- [checks/dma-events.py](../checks/dma-events.py) verifies the `apps/dma-events/` consumer, host decoder and C++ application binary interface (ABI).

To compile the freestanding AArch64 encoder object directly, run the command below.

```sh
clang -std=c11 -O2 -g -Wall -Wextra -Werror -Iinclude \
  --target=aarch64-none-elf -march=armv8-a -mstrict-align \
  -ffreestanding -fno-builtin -c drivers/dma/a733_dma.c \
  -o ~/.cache/sunstoneos/build/dma-a733.o
```

Historical evidence from retired standalone checks is kept in [dma.jsonl](evidence/dma.jsonl). Current board evidence lives in [memory-dma.jsonl](evidence/memory-dma.jsonl) and [audio.jsonl](evidence/audio.jsonl). Pause, hardware timeout modes, DMA1, IOMMU integration for DMA0 and fault containment under concurrent I2S0 and RAM traffic remain open.
