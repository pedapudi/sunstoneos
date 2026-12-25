# GPU implementation and remaining graphics work

The Allwinner A733 contains an Imagination PowerVR BXM-4-64 graphics processing
unit (GPU). Unlike a simple memory-mapped peripheral, a PowerVR GPU runs a
dedicated internal MIPS microcontroller that schedules compute and graphics
work on the GPU hardware. The ARM64 host processor communicates with that
firmware through shared ring buffers in RAM and a small set of control
registers.

The native FreeRTOS driver starts and manages this firmware and exposes three
application interfaces for compute and graphics. Board runs on the Orange Pi
Zero 3W have completed raw compute workloads, offscreen rendering with both
graphics interfaces, a Vulkan compute-to-transfer dependency, live clock and
voltage switching, and Mimus speech recognition. The
[GPU status](status/gpu.md) lists the tested inputs, measured rates, and
operating limits.

## The OS owns the GPU from its first open through retirement

By default (`SUNSTONE_GPU=ON`), the [OS build](../cmake/sunstone-os-core.cmake)
links the GPU service and compute queue into the OS image and verifies the
SHA-256 digest of the embedded firmware binary at configure time. Passing
`-DSUNSTONE_GPU=OFF` omits the GPU stack from the image. When an image includes
an application, OS initialization constructs the GPU service before the
FreeRTOS scheduler starts and binds the application's main task as the primary
GPU client. The GPU service worker task and the GPU interrupt both run on the
service core (CPU0).

The GPU stays powered off until the first compute context or graphics space
opens it. On that first open, the service worker acquires shared power and
clock leases, checks the hardware identity register and single-core mode,
publishes the firmware memory tables, and boots the internal MIPS processor.
[OS GPU owner](../apps/os/gpu.c), [A733 backend](../platform/a733/gpu_backend.c),
[firmware startup](designs/gpu-firmware-start.md)

The driver exposes three interfaces depending on the build configuration.

- **Raw compute queue.** The [raw compute API](../include/gpu_queue.h) admits
  precompiled compute shaders, device-visible memory leases, and bounded
  dispatch shapes. Shaders must pass offline review because the queue checks
  the descriptor and buffer bindings without proving every memory address a
  shader might compute at runtime. Submission copies the command descriptors
  and binds leased buffers in place, and the queue retains ownership of output
  buffers until the caller collects the generation-tagged completion record.
  An admitted peer task can join the primary client's address map, and
  additional independent contexts can run with their own program, GPU virtual
  address space, and firmware context. [Compute queue](designs/gpu-compute-queue.md)
- **Recorded-frame replay.** The [recorded-frame path](../include/gpu_render.h)
  builds a GPU virtual address space, render context, parameter free lists,
  and a render target from a recorded Mesa command stream, then reuses that
  target for later frames. Enable it with `-DSUNSTONE_GPU_RENDER=ON` and use
  the `vulkan-replay` application. [Replay design](designs/gpu-graphics.md)
- **Native Mesa Vulkan.** The [Mesa Vulkan interface](../include/sunstone_gpu_vulkan.h)
  accepts live render, compute, and transfer command streams from the
  statically linked SunstoneOS window-system layer (winsys) inside Mesa. The
  application allocates buffer objects and GPU virtual addresses, while the
  GPU owner publishes page tables, manages firmware objects, and submits the
  hardware command streams. Unmapping a buffer retains its backing pages until
  GPU translation caches are invalidated, and releasing an object waits for
  firmware cleanup. The Vulkan applications select this interface, require
  `-DSUNSTONE_GPU_RENDER=ON`, and render offscreen.
  [Vulkan driver and synchronization](designs/gpu-vulkan-on-board.md),
  [SDK build](../sdk/mesa/README.md)

A job completes only when the firmware advances its timeline word and any
required CPU cache maintenance for the buffer lease finishes. Hardware
interrupts wake the service worker and registered callers, which recheck the
completion predicate after waking. If a caller's wait times out, the completion
record remains owed to that caller. If a job's own deadline expires, the
service can start timeout recovery. Any completion already observed before a
reset remains collectible across recovery. If recovery cannot confirm that the
GPU is isolated and powered down, the service retains all allocated resources
and refuses to report a clean GPU retirement.

During normal shutdown, the OS seals new admission, retires accepted work,
verifies firmware power-off, and parks the platform hardware. A failure stop
uses a separate bounded quiesce request on the service worker and records any
completed outputs that the failed application abandoned without collecting.
[Owner waits](designs/gpu-owner-events.md), [OS stop](../apps/os/gpu.c),
[recovery isolation](designs/gpu-recovery-reset-readback.md)

The default operating point is 1008 MHz at 960 mV on the DCDC4 supply rail.
The optional low operating point of 600 MHz at 800 mV uses an acknowledged
firmware idle handshake, ordered voltage and clock changes, and a firmware
clock notification before work resumes. Board runs on port 3-1 verify startup
and shutdown at the 1008 MHz default point, and board runs on port 3-3 verify
live transitions from 1008 MHz to 600 MHz and back within one firmware session
while the NPU is stopped. Host models additionally cover transition races and
failure retention. [Vendor operating point](designs/gpu-vendor-default.md),
[performance transitions](designs/gpu-performance.md)

## Published sources identify an implementation path

PowerVR identifies each hardware revision with four numbers called BVNC
(Branch, Version, Number of cores, and Configuration). The driver in the
[board kernel](https://github.com/orangepi-xunlong/linux-orangepi/tree/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f)
selects BXM-4-64 revision 36.56.104.183, and SunstoneOS checks both the
firmware image metadata and the hardware identity register against this BVNC
on startup. Mesa's PowerVR documentation lists 36.56.104.183 as under
development and names 36.52.104.182 for its BXM-4-64 Vulkan conformance claim.
SunstoneOS board tests demonstrate specific compute and offscreen graphics
workloads on 36.56.104.183 and do not establish full Vulkan conformance.
[Firmware startup](designs/gpu-firmware-start.md),
[Mesa PowerVR support](https://docs.mesa3d.org/drivers/powervr.html)

Linux provides source references for the firmware application binary interface
(ABI), command encodings, and platform power sequencing. The native FreeRTOS
driver implements memory management, power coordination, synchronization, and
interrupt handling without Linux at runtime. The Mesa shader compiler runs on
the host to build precompiled raw compute programs and runs on the A733 CPU
inside native Vulkan applications for live pipeline compilation.
[Firmware and driver sources](vendor-firmware/gpu-and-npu-binaries.md),
[Mesa SDK sources](../sdk/mesa/README.md)

## Matching firmware runs on an internal MIPS processor

Imagination publishes `powervr/rogue_36.56.104.183_v1.fw` at firmware revision
`8a58f81883f7be458daa34e418cc4079f995b279`. The 131,072-byte file has SHA-256
`1db1c399c17401d1f79d46c880db81c724d748c784d4639433b076aba2f9c0d2`.
It contains 32-bit little-endian MIPS ELF (ELF32) machine code, firmware
version 1.1 build 6976702, and a version-3 information block. Its entry point
is `0xbfc00001`. Bit 0 selects the microMIPS instruction mode, and the aligned
byte address `0xbfc00000` lies in the boot-code segment.

[sources.lock.json](../sources.lock.json) pins the firmware binary and its
license file. Fetch both host artifacts before configuring a GPU build.

```sh
python3 tools/fetch-sources.py gpu-firmware gpu-firmware-license
```

Imagination distributes the firmware in binary form under `LICENSE.powervr`,
and the firmware information header includes an open-driver compatibility flag.
Any distribution containing the firmware must retain `LICENSE.powervr`. The
native loader parses an in-memory byte span embedded into the OS image, so
starting the GPU requires no runtime filesystem.

The final 4 KiB of the firmware file holds its information header and six
memory-layout entries. A separate 4 KiB device-information block immediately
precedes that footer and specifies one erratum-mask word, one enhancement-mask
word, two feature-mask words, and 29 feature-parameter words.

| Firmware section | MIPS virtual address | Allocation | Offset in allocation | Reserved bytes |
| --- | --- | --- | ---: | ---: |
| Main code | `0xc0000000` | Code | 0 | 94,208 |
| Exception code | `0x9fc02000` | Code | 94,208 | 4,096 |
| Boot code | `0xbfc00000` | Code | 98,304 | 4,096 |
| Private data | `0xc0032000` | Data | 0 | 12,288 |
| Boot data | `0xbfc01000` | Data | 12,288 | 4,096 |
| Stack | `0xcf600000` | Data | 16,384 | 4,096 |

The code allocation totals 102,400 bytes and the data allocation totals 20,480
bytes. Separating code and data lets the MIPS page tables grant execute
permission to code pages and write permission to private data pages. The
[MIPS preparation component](gpu-mips.md) builds the firmware page tables and
boot parameters from caller-supplied physical pages. In the OS image, the
reserved firmware constructor allocates these backing buffers from the OS
memory ledger.

## Native staging validates bounds before changing buffers

The [native staging API](../include/pvr_firmware.h) parses the ELF32 headers,
verifies the expected BVNC, and produces a staging plan for copying loadable
segments into the separate code and data buffers. It rejects out-of-bounds or
overlapping image ranges and requires the entry point to lie inside loaded
boot code. When copying, it revalidates the firmware image and destination
buffers before writing, zeroes both allocations, and copies each load segment.
A refused call leaves both buffers untouched. The caller owns the destination
allocations, their physical page lists, and their lifetimes.
[Loader source](../drivers/gpu/pvr_firmware.c),
[MIT notice](../drivers/gpu/LICENSE.pvr)

<a id="no-host-check-covers-staging-and-malformed-image-refusal"></a>

Historical host evidence in [gpu-implementation.jsonl](evidence/gpu-implementation.jsonl)
recorded standalone staging checks for the pinned firmware, byte-for-byte ELF
comparison, and malformed-image and invalid-buffer refusals. Those standalone
checks were later removed from the active host suite. Current native board
startup and workload runs exercise the staging code directly with the pinned
firmware image. [Firmware startup evidence](evidence/gpu-firmware-start.jsonl)

<a id="device-boot-and-workload-submission-remain-outstanding"></a>

## General graphics and recovery qualification remain open

The board graphics results cover finite offscreen workloads. Connecting GPU
rendering to a physical display still requires a qualified scanout handoff and
a connected display sink. Multiple concurrent Vulkan render targets, free-list
growth, and reset notification routing currently have host model coverage and
need board verification. Live clock switching while both accelerators are
active, critical thermal shutdown, and fault recovery with external GPU DMA
traffic still in flight remain open physical qualification items.
[Display status](status/display-g2d.md), [GPU status](status/gpu.md)
