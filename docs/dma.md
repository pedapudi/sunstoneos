# DMA controller implementation and qualification requirements

The native [descriptor encoder](../drivers/dma/a733_dma.c) builds finite and
cyclic DMA chains for incrementing memory and fixed peripheral FIFO ports and
validates DMA0's inherited fabric and peripheral clock registers.

One straight-line device owner task on core 0 ([apps/os/dma.c](../apps/os/dma.c),
[apps/os/audio.c](../apps/os/audio.c), [apps/os/dma-internal.h](../apps/os/dma-internal.h))
owns DMA0 (`0x04601000`, GIC INTID 143): channel 0 serves I2S0 microphone
capture or playback and channel 1 serves RAM copies of up to 4 KiB
([include/sunstone_dma.h](../include/sunstone_dma.h)). Secure EL3 opens DMA0
before EL1 starts ([apps/os/dma-open.c](../apps/os/dma-open.c)). Until the first
copy or capture open, EL1 touches neither DMA0 nor its clock lease. On first use
the owner validates static MMIO and buffer mappings and the GIC route once,
leases `A733_CLOCK_DMA0` and its fabric parents, and verifies the EL3-adopted
state. Steady-state copies and I2S transfers access private channel registers
directly without `AT` translations or the global register lock. Host checks in
[checks/dma-audio-owner.py](../checks/dma-audio-owner.py) exercise the real
owner under AddressSanitizer and UndefinedBehaviorSanitizer.

Calling the encoder alone performs no hardware access and does not transfer
buffer ownership to a device. Before physical DMA experiments, qualify the independent
watchdog and a reset path that returns to ROM without executing storage code.
See [recovery requirements](watchdog.md).

## Hardware facts and unresolved addressing

The pinned [board kernel DMA driver](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/dma/sunxi-dma.c)
defines the A733 controller as `dma-v106`, with per-channel interrupt registers
and 35-bit data addressing. The downloaded source has SHA-256
`d60e6598835ddf16b1f2374f746abd82da507dfefeb16edade9a0f7021b3d3bb`.
Its hardware definitions inform the native encoder; the Linux driver is not a
runtime dependency.

The pinned [device tree](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/arch/arm64/boot/dts/allwinner/sun60iw2p1.dtsi)
describes DMA0 with 16 channels and 64 request IDs. The
[A733 datasheet](https://dl.radxa.com/cubie/a7a/docs/hw/datasheet/A733_Datasheet_V0.93.pdf),
section 3.9.4, lists two 16-channel controllers. The pinned A733 User Manual
V1.00 confirms DMA1's address and register layout. Its domain-specific request
routing and current ownership remain unresolved; executable DMA1 support is
unimplemented.

| DMA0 resource | Reference value or behavior |
| --- | --- |
| Register window | `0x04601000`, size `0x2000` |
| Interrupt | SPI 111, GIC interrupt ID 143 |
| Channel block | Controller base plus `0x100 + channel * 0x40` |
| Channel enable, pause, descriptor | Channel offsets `0x00`, `0x04`, `0x08` |
| Channel interrupt enable and pending | Channel offsets `0x34`, `0x38`; pending bits are cleared by writing ones |
| Controller busy bitmap | Controller offset `0x30` |
| CPU and always-on processor interrupt routing | Controller offsets `0x34`, `0x38` |
| Reference processor partition | CPU channels 0–7; always-on processor channels 8–15 |
| Access widths and burst lengths | Widths 1, 2, 4 bytes; bursts 1, 4, 8, 16 accesses |

The routing values are the kernel's initialization policy. They do not establish
the attached board's current routing or exclusive ownership of an idle channel.
Controller-global interrupt banks used by older sunxi DMA revisions do not
describe this revision's per-channel registers.

## DMA1 request routing remains unresolved

The A733 User Manual V1.00, section 13.1.6, lists both controllers under the
same register layout. Its interrupt table and CCU descriptions establish these
DMA1 resources:

| DMA1 resource | Source-defined value |
| --- | --- |
| Register base | `0x04024000`; 16 channel blocks at `+0x100 + channel * 0x40` |
| CPU interrupts | Nonsecure interrupt ID 145; secure interrupt ID 146 |
| Bus gate and reset | CCU `0x0200270c`, gate bit 0 and reset-release bit 16 |
| Memory-interface gate | CCU `0x020025e4`, bit 3; preserve every unrelated field |
| Channel security | Controller `+0x20`; one means nonsecure for each channel |
| Interrupt destinations | Controller `+0x34` CPU and `+0x38` CPUS channel masks |

The pinned Linux CCU source independently defines the DMA1 gate/reset and
memory-interface gate. Its source label `dcxo` does not establish the transfer
clock rate. The manual identifies AHB as the working clock and describes the
DMAC's AHB/MBUS interfaces. Existing normalized fabric/REF ownership must remain
held; this audit authorizes no parent retuning.

The request table cannot yet authorize a DMA1 DRAM copy. Section 13.1.1 says
one controller is in the CPUX domain and the other is in CPUS. Table 13-2 in
section 13.1.4.1 explicitly describes CPUX source and destination requests,
with SRAM at request 0 and DRAM at request 1. The common register list does not
extend that table to the other domain. The pinned Linux device tree exposes
only DMA0; its effective driver uses `DRQ_SDRAM=0` for memory copies. Neither
source establishes the DMA1/CPUS DRAM request value. A bounded search of
published A733/sun60iw2 DMA1 and RTOS HAL definitions found no resolving primary
source. This is an unresolved applicability conflict, rather than authority to
choose either value.

The smallest proposed operation is the existing DMA-copy application's finite
1,024-byte channel-0 copy, using its retained descriptor/source/destination pool,
service result/reap protocol and immutable copied-result observer. The core
controller and native memory adapter already accept a base address. Platform
startup, the service singleton and result admission still restrict it to DMA0.
An eventual extension needs two fixed controller profiles, selected once from
the immutable handoff and bound to the platform addresses, exclusive clock
token, native allowlist and service base. A union of both register allowlists
would permit access under the wrong controller's token.

Semantic RAM endpoints should remain RAM throughout mapping validation. Once
the request value is established, the owned controller profile can select its
hardware encoding inside submission, where descriptors are rebuilt. DMA1 FIFO
and cyclic modes need no admission in this first operation. Existing DMA0
descriptor bytes and its single-controller-per-image service remain supported.

Physical admission must independently exclude and drain every prior CPU,
remote-processor, channel, route and peripheral producer. It must also establish
nonsecure controller access, selected-channel permissions and descriptor/data
firewall access through the admitted lifecycle. The security register's reset
default cannot supply those facts. Section 13.1.4.4 describes secure-only DMAC
access with TrustZone enabled and secure channel defaults, conflicting with the
nonsecure reset bits in section 13.1.7.1. Neither passage authorizes a nonsecure
CPU read of `+0x20`. The zero readback described in section 13.1.4.4 concerns
DMA reads of secure memory, not CPU reads of protected registers.

The native allowlist therefore excludes `+0x20`. A future security observation
needs separate source-backed access authority or a qualified trusted-firmware
record; startup must not probe unknown register visibility. No security write,
remote-core shutdown, inherited drain or recovery can be inferred from an idle
controller. Failure must retain the pool, controller and parent leases.
Remote ownership remains a physical blocker without reopening the separate
management-core investigation.

The audit used the existing cached primary sources:

| Source | Pin and local cache |
| --- | --- |
| A733 User Manual V1.00, sections 13.1.1, 13.1.4.1, 13.1.6–7, 4.1.6.84 and 4.1.6.86 | `sources.lock.json:a733-user-manual-1.00`, SHA256 `cdd77e5779d3c69d41b5f237f3db3db51c67fdf0f3aca9a2eedc77d9420f248d`; `sources/camera-research/A733_User_Manual_V1.00.pdf` and extracted text |
| Linux DMA driver | Revision `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`, SHA256 `d60e6598835ddf16b1f2374f746abd82da507dfefeb16edade9a0f7021b3d3bb`; `sources/dma-platform/sunxi-dma.c` |
| Linux device tree | Same revision, SHA256 `1c7313f655bdc4d018201664adcb1fa1d100280388b8975e193ebbfc6ad4ddfa`; `sources/dma-platform/sun60iw2p1.dtsi` |
| Linux CCU driver | Same revision, SHA256 `1d32bb8555f8ff205d35210f638f9d42cc28aa9295c46963aa1c810d47b06d77`; `sources/dma-platform/ccu-sun60iw2.c` |

Cache paths are relative to `~/.cache/sunstoneos/`. Source URLs and hashes are
also preserved in `sources/dma-platform/manifest.json` and the existing source
lock.

## The implemented encoder preserves DMA0 address fields

Data address bits 32–34 occupy descriptor parameter bits 11–13 for the source
and 15–17 for the destination. The encoder retains the original 64-bit input
addresses until it writes both the low words and these high fields.

Descriptor addresses have a separate unresolved encoding. The kernel's
scatter/gather path puts two high address bits into the low descriptor word,
while its memory-copy path does not perform that transformation. The pinned
[bootloader header](https://github.com/orangepi-xunlong/u-boot-orangepi/blob/b791be842935b27268ae3d00e943a9075495f30a/arch/arm/include/asm/arch-sunxi/dma.h)
also defines a descriptor-high register at channel offset `0x3c`.
The inspected bootloader driver does not program that register.
Until this is resolved, the encoder accepts linked descriptors only below
`0xfffff800` (`A733_DMA0_DESCRIPTOR_LIMIT`), the end-of-chain marker. This
check is the only descriptor-limit check on a controller submit. Data addresses
up to `A733_DMA0_DATA_LIMIT` (2^35) remain representable.
[DMA address widths](dma-address-width.md) give the rule for every DMA master.
Register state and physical address reachability still require qualification.

## Encoder contract

The [C interface](../include/a733_dma.h) accepts explicit DMA bus addresses.
It never converts a CPU pointer into a bus address. The caller supplies a
64-byte-aligned descriptor array and its corresponding aligned bus address.
Input segments must remain immutable during the call. The output allocation
must be exclusively accessible and contain at least the stated number of slots.

Each slot contains six little-endian words followed by zero padding:

| Byte offset | Field |
| --- | --- |
| 0 | Source and destination request, width, burst, and address mode |
| 4 | Low 32 source address bits |
| 8 | Low 32 destination address bits |
| 12 | Transfer length in bytes |
| 16 | Normal wait value 8 and upper data address fields |
| 20 | Next slot's bus address, or `0xfffff800` for the final slot |
| 24–63 | Zero padding; each descriptor occupies a separate 64-byte slot |

Request ID zero selects incrementing memory. IDs 1–63 select a fixed FIFO port;
the service integrating a peripheral must validate its actual request ID and
port address. The encoder accepts memory-to-memory, memory-to-FIFO, and
FIFO-to-memory segments. It rejects FIFO-to-FIFO segments.

A segment holds 1 byte through 2^25-1 bytes, the width of the descriptor's
byte-counter field (User Manual V1.00, section 13.1.4.2). A chain holds as many
segments as the caller's descriptor capacity allows, at most 0xfffff800 / 64,
because each 64-byte descriptor links to the next by a 32-bit address below the
end-of-chain marker. Lengths must be multiples of both endpoint
widths. Each address must align to its endpoint's width.
The complete addressed range must end at or below `A733_DMA0_DATA_LIMIT` (2^35).
For a fixed port, that range is one bus access wide.

All segments are validated before any output byte changes. Invalid input leaves
the output allocation untouched. Validation rejects descriptor overlap with
input metadata or addressed data, overlapping memory destinations, and any
memory destination that overlaps a source anywhere in the chain.
Read-only source ranges may overlap. Repeated FIFO ports are allowed, but a
fixed port cannot overlap a range described as memory.

These checks compare supplied bus addresses. They cannot detect two bus
addresses mapped to the same physical memory or CPU aliases of data buffers.
The future mapping service must reject those conflicts and establish valid RAM,
peripheral, and descriptor mappings. The encoder does not validate the I/O memory
management unit (IOMMU), cache ownership, or conflicts with other active channels.

## Controller ownership and completion

The application can assign RAM copies to main or one worker. The task that
opens the service uses `ss_dma_wait_until` for both command replies and
transfer completion. After each wait it retries the pending operation.
Under the [copy protocol](../include/sunstone_dma.h),
`ss_dma_submit(src_offset, dst_offset, bytes)` copies a range between
two 4,096-byte pages. Use `ss_dma_submit(0, 0, buffers.bytes)` for a full page.
The pinned driver’s `sun6i_dma_prep_dma_memcpy` uses a linear descriptor
with request 0, burst 8 and 4-byte widths. The OS keeps the exact byte
count and uses the widest width that divides both offsets and the count. For linear
memory the controller aligns its own bursts (A733 User Manual V1.00,
§13.1.4.7). Cache maintenance covers whole 64-byte lines. Cleaning the
destination before invalidating it preserves untouched bytes in the first and last lines.

The core-0 owner task ([apps/os/dma.c](../apps/os/dma.c)) serializes channel 0
(I2S0 RX) and channel 1 (4 KiB RAM copy) and handles INTID 143 directly:

- **Adoption (once on first use):** validates MMIO and static buffer mappings
  with `a733_mapping_check`, checks the EL3 GIC route (level-sensitive, core 0,
  priority `0xd8`), leases `A733_CLOCK_DMA0` with fabric/PERI0/REF/OSC parents,
  snapshots shared CCU words under `A733_PLATFORM_REGISTER_LOCK`, and verifies
  all 16 channels quiet, `CPU_ROUTE == 0xffff`, `MCU_ROUTE == 0`, and
  `AUTO_GATE == 4`.
- **Channel operations:** `os_dma0_ch_claim` verifies quiet/routed state and
  saves `DESCRIPTOR`; `os_dma0_ch_submit` programs `DESCRIPTOR`, `IRQ_ENABLE`
  (`12` for finite queue-end + timeout, `10` for cyclic package-end + timeout),
  reads them back, and enables the channel; `os_dma0_ch_stop` runs the vendor
  mask-pause-disable-resume-drain sequence, clears pending bits, verifies idle
  and quiet, and restores `DESCRIPTOR`.
- **Interrupt and cache handling:** `os_dma0_irq` masks INTID 143 and wakes
  `os-dma`; the owner checks channel pending bits, cleans/invalidates data and
  descriptor cache lines as required, and rearms INTID 143 only while at least
  one channel is active.
- **Fault containment and stop:** a DMA0 fault stops active channels, notifies
  `os_audio_on_dma_fault`, masks and retires INTID 143, verifies adopted state
  and releases the clock lease (or retains it if state is unverified), marks
  `OS_SERVICE_DMA` absent, and lets the board continue.

Pause, hardware timeout modes, DMA1, IOMMU integration, and concurrent
peripheral workloads remain open. Physical tests of `apps/dma-events/` and
`apps/all-services/` qualify copy-channel and I2S0 transfers on hardware.

## Descriptor encoder build

No host check follows descriptor links through simulated RAM and FIFO ports,
covers all eight values of the upper address bits, all supported widths and
bursts, FIFO order in both directions, field packing against a fixed byte
vector, the last permitted descriptor slot, the 35-bit data limit or a range
crossing 4 GiB. The encoder is designed so that an invalid later segment leaves
the whole descriptor pool unchanged. The AArch64 compilation passes with
warnings treated as errors.

No board requests have been issued. Physical transfer, cache coherence,
interrupt and recovery qualification remain outstanding.

The AArch64 object builds with:

```sh
clang -std=c11 -O2 -g -Wall -Wextra -Werror -Iinclude \
  --target=aarch64-none-elf -march=armv8-a -mstrict-align \
  -ffreestanding -fno-builtin -c drivers/dma/a733_dma.c \
  -o ~/.cache/sunstoneos/build/dma-a733.o
```

## Controller build

No host check models the controller with separate CPU and device copies of RAM
(so that missing source or descriptor cleaning shows up), or covers memory and
FIFO streams, shared sources, conflicts between writable cache lines,
completion before bus drain, ignored start/stop writes, descriptor
configuration and restoration failures, uncleared events, changed processor
routing, cancellation, timeout precedence, counter wrap, a deadline consumed by
cache preparation, the interrupt-wait margin, a pending half-package event, or
writes to global registers or to channels assigned to the always-on processor.
The controller refuses a chain whose second descriptor crosses `0xfffff800`
with no descriptor, cache or register change; on a channel that is not quiet
the same chain enters recovery. A chain that ends at that limit completes. No
host check covers these paths either.

The AArch64 object compiles with warnings treated as errors. With the pinned
Clang 21 toolchain its code occupies 7,216 bytes, with no static data or BSS.
The object references the descriptor encoder and `memcpy`; final platform
linkage remains outstanding. No physical device requests have been issued.

```sh
clang -std=c11 -O2 -g -Wall -Wextra -Werror -Iinclude -Iruntime/include \
  --target=aarch64-none-elf -march=armv8-a -mstrict-align \
  -ffreestanding -fno-builtin -c drivers/dma/a733_dma_controller.c \
  -o ~/.cache/sunstoneos/build/dma-controller-a733.o
```

The recorded results of the removed host checks are in [the evidence record](evidence/dma.jsonl).
