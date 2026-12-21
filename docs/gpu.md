# GPU implementation and remaining graphics work

The native FreeRTOS driver runs PowerVR firmware and exposes a compute queue,
a recorded-frame replay interface and a Mesa Vulkan interface. Board runs have
completed raw compute, offscreen rendering with both graphics interfaces, a
Vulkan compute-to-transfer dependency and Mimus recognition. The
[GPU status](status/gpu.md) gives the tested inputs and operating limits.

## The OS owns the GPU from its first open through retirement

The [OS build](../cmake/sunstone-os-core.cmake) links the compute queue in
every OS image and verifies the hash of the embedded firmware. An image with
an application constructs the service before scheduling and binds the
application's main task as the GPU client. The service worker and GPU
interrupt run on the service core. The first compute context or graphics
space opens the cold device. The worker acquires shared power and clock
resources, checks the GPU identity and core mode, and starts the firmware.
[OS GPU owner](../apps/os/gpu.c), [A733 backend](../platform/a733/gpu_backend.c),
[firmware startup](designs/gpu-firmware-start.md)

- The [raw compute API](../include/gpu_queue.h) admits precompiled programs,
  device-visible leases and bounded job shapes. The program must pass offline
  review because the queue validates its descriptor and bindings without
  proving every shader memory access. The native submit path copies descriptors
  and binds leased buffers in place. The queue retains output ownership until
  the caller collects its generation-tagged completion. An admitted peer can
  join the owner's map. An independent context uses its own program, address
  space and firmware context. [Compute queue](designs/gpu-compute-queue.md)
- The [recorded-frame path](../include/gpu_render.h) builds a GPU address
  space, render context, free lists and render target from a recorded Mesa
  workload. It can reuse the target for later frames. Link it with
  `SUNSTONE_GPU_RENDER=ON` and use the `vulkan-replay` application.
  [Replay design](designs/gpu-graphics.md)
- The [Mesa Vulkan interface](../include/sunstone_gpu_vulkan.h) takes live
  render, compute and transfer streams from the statically linked SunstoneOS
  winsys. The application allocates buffer objects and GPU virtual addresses.
  The GPU owner publishes page tables, owns firmware objects and submits the
  streams. An unmap retains backing through translation invalidation. Object
  release also requires firmware cleanup. The Vulkan fixtures select this
  interface and require `SUNSTONE_GPU_RENDER=ON`. They render offscreen.
  [Vulkan driver and synchronization](designs/gpu-vulkan-on-board.md),
  [SDK build](../sdk/mesa/README.md)

Completion requires the matching firmware timeline and any CPU cache
maintenance required by the lease. Interrupts notify the worker and
registered callers, which recheck completion after waking. A caller wait
timeout leaves a record owed. A job deadline can start recovery. An observed
completion remains collectible across a reset. If recovery cannot prove
isolation, the service retains outstanding resources and the stop cannot
claim GPU retirement. Normal stop seals admission, retires accepted work,
verifies firmware shutdown and parks the platform. The failure stop has its
own bounded worker request and can account for abandoned output.
[Owner waits](designs/gpu-owner-events.md), [OS stop](../apps/os/gpu.c),
[recovery isolation](designs/gpu-recovery-reset-readback.md)

The default operating point is 1008 MHz at 960 mV. The optional 600 MHz at
800 mV uses an acknowledged firmware idle, ordered voltage and clock changes,
and firmware notification before work resumes. A board run establishes
startup and shutdown at the default point. Live transitions have host
evidence. [Vendor operating point](designs/gpu-vendor-default.md),
[performance transitions](designs/gpu-performance.md)

## Published sources identify an implementation path

PowerVR identifies GPU revisions with four numbers called BVNC. The older
driver in the [board kernel](https://github.com/orangepi-xunlong/linux-orangepi/tree/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f)
selects BXM-4-64 revision 36.56.104.183. The firmware identity and hardware
profile are checked on startup. Mesa's PowerVR documentation lists this
revision under development and identifies 36.52.104.182 for its BXM-4-64
Vulkan conformance claim. The SunstoneOS tests demonstrate specific
workloads on 36.56.104.183. [Firmware startup](designs/gpu-firmware-start.md),
[Mesa PowerVR support](https://docs.mesa3d.org/drivers/powervr.html)

Linux supplies source references for the firmware ABI, command encodings
and platform sequencing. The native FreeRTOS implementation provides
runtime memory management, power, synchronization and interrupts. The
Mesa compiler runs on the host for precompiled queue programs and on the
A733 in the native Vulkan application for live pipeline creation.
[Firmware and driver sources](vendor-firmware/gpu-and-npu-binaries.md),
[Mesa SDK sources](../sdk/mesa/README.md)

## Matching firmware runs on an internal MIPS processor

Imagination publishes `powervr/rogue_36.56.104.183_v1.fw` at firmware revision
`8a58f81883f7be458daa34e418cc4079f995b279`. The 131,072-byte file has SHA-256
`1db1c399c17401d1f79d46c880db81c724d748c784d4639433b076aba2f9c0d2`.
It contains ELF32 little-endian MIPS code, firmware version 1.1 build 6976702,
and a version-3 information block. Its entry is `0xbfc00001`. Its low
bit selects an instruction mode, and the byte address lies in the boot-code
segment.

[sources.lock.json](../sources.lock.json) pins the firmware and its accompanying
license. Fetch the two host-side artifacts with the source tool.

```sh
python3 tools/fetch-sources.py gpu-firmware gpu-firmware-license
```

Imagination distributes the firmware in binary form under `LICENSE.powervr`.
The information header includes an open-driver compatibility flag.
Retain that license with distributed firmware. The native loader accepts an
in-memory byte span, so firmware preparation requires no runtime filesystem.

The file's final 4 KiB contains its information header and six memory-layout
entries. A separate 4 KiB device-information block precedes that footer.
Its counts describe one erratum-mask word, one enhancement-mask word,
two feature-mask words, and 29 feature-parameter words.

| Firmware section | MIPS virtual address | Allocation | Offset in allocation | Reserved bytes |
| --- | --- | --- | ---: | ---: |
| Main code | `0xc0000000` | Code | 0 | 94,208 |
| Exception code | `0x9fc02000` | Code | 94,208 | 4,096 |
| Boot code | `0xbfc00000` | Code | 98,304 | 4,096 |
| Private data | `0xc0032000` | Data | 0 | 12,288 |
| Boot data | `0xbfc01000` | Data | 12,288 | 4,096 |
| Stack | `0xcf600000` | Data | 16,384 | 4,096 |

Code totals 102,400 bytes and data totals 20,480 bytes. These are CPU staging
buffers. The [MIPS preparation component](gpu-mips.md) constructs firmware
page tables and boot parameters from caller-supplied physical pages. Platform
allocation uses the OS memory ledger through the reserved firmware constructor.

## Native staging validates bounds before changing buffers

The [native staging API](../include/pvr_firmware.h) validates the firmware
format and expected device, then builds a plan for copying ELF segments into
separate buffers. It rejects out-of-bounds or overlapping image ranges and
requires that the entry lie in loaded boot code. Staging revalidates the
image and all buffers before writing, zeroes the allocations and copies the
load segments. Refusal leaves both buffers unchanged. The caller owns the
allocations, their physical aliases and their lifetime. The
[MIPS preparation component](gpu-mips.md) supplies firmware page tables and
boot parameters. [Loader source](../drivers/gpu/pvr_firmware.c),
[MIT notice](../drivers/gpu/LICENSE.pvr)

<a id="no-host-check-covers-staging-and-malformed-image-refusal"></a>

The retained host evidence records the standalone staging checks for the
pinned firmware, byte-for-byte ELF comparison, and malformed-image and
invalid-buffer refusals. These checks were removed from the active suite.
Native board startup and workload runs separately establish that firmware
loading works with the pinned image. [Staging evidence](evidence/gpu-implementation.jsonl),
[firmware startup evidence](evidence/gpu-firmware-start.jsonl)

<a id="device-boot-and-workload-submission-remain-outstanding"></a>

## General graphics and recovery qualification remain open

The offscreen results cover finite workloads. Display integration needs a
qualified scanout path and sink. Multiple Vulkan targets, free-list growth
and reset notification routing have host coverage and need board tests.
Thermal transitions, critical shutdown and recovery with external memory
traffic in flight need physical qualification under representative concurrent
work. [Display status](status/display-g2d.md), [GPU status](status/gpu.md)
