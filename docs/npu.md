# NPU implementation and model format

SunstoneOS executes compiled Network Binary Graphs (NBGs) on the Allwinner A733
Neural Processing Unit (NPU) through a native FreeRTOS device service. An NBG
file packages tensor shapes, quantization parameters, neural operations,
weights, and relocation records (offsets that the loader patches with device
virtual addresses after reserving memory). The OS image links the native loader
and device driver, while each application supplies its own compiled graphs at
open or run time. Board measurements and remaining qualification gaps live in
[NPU status](status/npu.md).

## The application declares its memory and execution mode at open

The [OS build](../cmake/sunstone-os-core.cmake) links the NBG loader, NPU
runtime, controller core, interrupt adapter, and both application interfaces.
At OS boot, `os_npu_start` claims the NPU's power-domain row and starts the
bootstrap and client tasks, leaving the NPU unpowered and unmapped until an
application calls `ss_npu_open`. On first open, the bootstrap task computes
memory requirements from the declaration, acquires the device pool from the
memory ledger below the 4 GiB physical boundary, runs the
[platform startup sequence](designs/npu-platform.md) (clocks, power domain,
and shared Static RAM routing), verifies the 800 mV supply and operating point,
starts the controller, and installs private 32-bit NPU page tables.

Startup, synchronous restart, and new queue dispatches require fresh readings
from all five on-die thermal channels. [Passive throttling](designs/thermal-owner-events.md)
permits inference while readings remain fresh, whereas a terminal thermal stop
ends NPU admission for the boot.

The application passes a `struct ss_npu_config`
([`include/sunstone_app.h`](../include/sunstone_app.h)) declaring resident slot
count, graph count, tensor and graph byte bounds, maximum in-flight jobs,
zero-copy tensor links, and joined command sequences. The runtime reserves
regions for commands, descriptors, coefficients, inputs, outputs, and scratch
with unmapped 4 KiB guard pages between allocations. The loader copies graph
bytes into kernel-private memory before checking container structure, command
templates, and relocations. Applications may pass a packed graph bundle at open
for per-graph sizing (sealing the catalogue) or declare uniform bounds and
register graphs individually at run time. See
[declarations and allocation](designs/npu-resources.md) and
[loader admission](designs/npu-loader-admission.md).

Two execution modes are selected by `in_flight` in `struct ss_npu_config`.

- **Synchronous service (`in_flight = 1`).** `ss_npu_run` loads the requested
  model into the single slot, copies concatenated logical input tensors through
  a mailbox, and copies outputs back after completion. Repeat the call with
  identical arguments while it returns `0` (pending). The positive timeout in
  microseconds bounds hardware execution, while `OPEN`, `LOAD`, and `CLOSE` use
  separate owner waits. Generic Interrupt Controller (GIC) interrupt ID 97
  routes to core 1 by default (or core 0 in `SUNSTONE_LATENCY_NPU` builds) and
  wakes the service worker to invalidate output caches before copying results.
  A recovered NPU Memory Management Unit (MMU) exception returns `-3` (with
  fault details available from `ss_npu_last_fault`) and leaves the session
  usable for subsequent jobs. `ss_npu_close` stops the NPU locally, and a later
  `ss_npu_run` restarts it while preserving registered graphs and the loaded
  slot ([lifecycle](designs/npu-lifecycle.md)).
- **Resident queue (`in_flight > 1`).** One trusted producer task pinned to the
  NPU interrupt core (`ss_npu_core()`) opens the
  [public queue ring](../include/sunstone_npu_queue.h) with `ss_npu_queue_open`
  or `ss_npu_queue_open_linked`. Call `ss_npu_core()` in the application's init
  hook before choosing main-task affinity if the main task submits jobs. The
  producer runs at Exception Level 1 (EL1) in the
  [shared address space](memory-protection.md). Submitting to an idle queue
  issues supervisor call `svc #120` to ring the hardware doorbell
  ([`apps/os/npu-queue.c`](../apps/os/npu-queue.c)), and IRQ 97 retires each
  completed job and chains the next eligible entry in First-In, First-Out
  (FIFO) order. Each submission specifies a positive timeout up to 1,000,000 µs
  (1 s). A full ring returns `0` (backpressure) until the producer releases
  completed receipts in FIFO order (`ss_npu_queue_release`). Before reading or
  writing a tensor, the producer acquires its buffer group after the group's
  last queued use (`ss_npu_queue_acquire` or `ss_npu_queue_acquire_handle`) and
  marks CPU writes with `ss_npu_queue_dirty` before resubmitting. Releasing a
  receipt returns ring capacity only and never grants CPU access to buffers.
  `ss_npu_queue_close` drains the ring and stops the NPU locally, and is final
  for the OS lifetime ([queue design](designs/npu-resources.md)).

The [lifecycle application](../apps/npu-lifecycle/main.c) shows the
synchronous sequence. For open, graph registration, execution and close,
retry a pending result (`0`) after waiting. Advance only on `1`. A negative
result is a failure. Never consume the output of a failed submission.

## A joined sequence has one completion fence

Before its first submission, the resident queue producer can call
`ss_npu_queue_register_sequence` with an ordered list of distinct resident
handles. The owner copies each part's command stream into reserved read-only
device memory and rebases internal `LINK` addresses. Each part keeps its device
cache flush and stall, and only the final part emits a completion event and
`END`. A joined handle operates on its parts' tensors and merges their buffer
leases, while the individual part handles remain submittable under that merged
lease.

Because the hardware fetch field holds 16 bits of 8-byte units, one fetch covers
at most 524,280 bytes. The sequence builder
([`drivers/npu/a733_npu_sequence.c`](../drivers/npu/a733_npu_sequence.c))
supports longer streams using 64-byte-aligned forward `LINK` commands within
the reserved command space and 32-bit device address range. Host checks
([`checks/npu-queue.c`](../checks/npu-queue.c)) test `LINK` transitions across
fetch boundaries, and board runs verify both the
[single-fetch join](https://github.com/pedapudi/sunstoneos/issues/15) and the
[two-fetch ReLU](#prepare-the-two-fetch-relu-pair) and
[two-fetch Swish-plus-multiply](#prepare-swish-and-multiplication-across-two-fetches)
pairs under one completion fence after idle gating
([board evidence](evidence/npu.jsonl)).

## The supported NPU power boundary preserves shared SRAM

The Orange Pi Zero 3W V1.2 schematic connects NPU `VDD` to the always-on
800 mV AXP8191 DCDC2 rail shared with SoC-side Dynamic RAM (DRAM) and the
system fabric. The driver verifies that 800 mV supply without changing its
voltage. Power Control Kit (PCK-600) domain 4 is an internal power switch
separate from the external regulator. *A733 User Manual V1.00* section 2
requires NPU domain 4 to remain powered while shared Static RAM (SRAM) at
`0x00074000`–`0x000f3fff` is in use, and the boot Read-Only Memory (ROM) uses
that SRAM for its stack and USB FEL scratchpad. The power-domain provider
therefore refuses domain-4 power-off, matching the vendor board configuration
([platform sequencing](designs/npu-platform.md),
[ROM SRAM use](vendor-firmware/boot-rom-and-boot0.md)).

The default high operating point for admitted chip speed bins (`vf0201`,
`vf0400`, `vf0500`, including both current boards at code 4) is 852 MHz at
800 mV. The performance service can switch `PLL_NPU` to the optional 492 MHz
point at 800 mV while the NPU is locally stopped. During resident queue
operation, the idle power owner can gate the NPU's internal clocks after 10 ms
of idle (empty queue, full hardware idle `0x7fffffff`, and quiescent IRQ 97),
and the next doorbell ungates them in place within microseconds. Local stop is
a deeper transition that retires the controller and interrupt, closes CCU
module and bus gates, asserts AHB, AXI, and core resets, and restores CPU
routing of shared SRAM. Both transitions keep domain 4 and DCDC2 powered
([idle gating](designs/npu-idle-power-owner.md),
[local stop](designs/npu-lifecycle.md)).

A terminal thermal `STOP` closes admission. The synchronous service drains or
cancels its active job within the stop window, and the resident queue stops
accepting entries and waits for its active job within that bound. The direct
queue checks completion time on IRQ 97, while the power owner checks for a
missing interrupt at the earlier of the job deadline and its next 10 ms alarm.
After resuming from gated idle, the producer wakes the power owner so even a
hung first job expires on time. Faults retain resources until quiescence is
proven, with the hardware watchdog (`WDT0`) serving as last-resort board
recovery ([owner events](designs/npu-owner-events.md),
[watchdog](watchdog.md)). Gate and resume timing is measured on hardware, while
electrical current savings, fault recovery while gated, and active-timeout
recovery under concurrent load remain open.

## Hardware and available driver source

| Resource | Reference value |
| --- | --- |
| Registers | Physical `0x03600000`, length `0x1000` |
| Interrupt | Shared Peripheral Interrupt (SPI) 65, GIC INTID 97, level high |
| Clocks | NPU core and parent `PLL_NPU`, bus, MBUS gate, and AHB gate |
| Resets | NPU core, AXI, and AHB |
| Power domain | PCK-600 domain 4 (`0x07064000`) |
| Product ID and revision | `0x1000003b` and `0x9202` |
| Feature database entry | One VIP engine, eight neural processing units, 512 KiB internal SRAM, 32-bit device virtual addresses |

The pinned board kernel supplies Linux VIPLite 2 reference source under
`bsp/drivers/npu/aw_nna_vip/vip2`, with dual MIT/GPL licensing on core
hardware, memory, and scheduling files. SunstoneOS uses native FreeRTOS
register, memory, scheduling, and interrupt code with no external NPU firmware
blob, while DDR training still uses the pinned boot firmware
([board kernel](https://github.com/orangepi-xunlong/linux-orangepi/tree/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f),
[source record](sources.md)).

## Compiling and running models

The ONNX and LiteRT importers build the [native compiler](../tools/npu/README.md)
from source on the host. The application supplies the resulting graphs to
SunstoneOS and submits work to the A733 NPU. Building the OS uses Clang/LLD.
The pinned ACUITY 6.30.22 and Vivante IDE 5.11.0 tools remain available for
comparison and workloads the native compiler cannot yet build
([compiler provenance and licenses](npu-compiler.md)).

The pinned Vivante SDK's `nbinfo` inspector, `libNBGlinker.so`, `libVIPhal.so`,
and host simulator serve as offline reference tools and stay outside FreeRTOS.
The native loader admits supported profiles of NBG versions `0x1001e` and
`0x20000` and verifies their checksums, while the older TIM-VX parser supplies
format reference through `0x10014` and the Python inspector below covers
`0x1001e` ([SDK provenance](sources.md),
[native checksum handling](nbg-checksum.md)). The [native compiler and emulator](../tools/npu/README.md) support specific
operations and the Mimus encoder. The pinned host SDK provides independent
comparisons and covers other models ([remaining differences](status/npu.md)).

## Structural inspection is implemented

Inspect a compiled `0x1001e` NBG file on the host with `tools/inspect-nbg.py`.

```sh
python3 tools/inspect-nbg.py /path/to/network_binary.nb
```

The script memory-maps the file, validates section ranges, and prints JSON
decoded from the 592-byte little-endian header (containing 27 section
descriptors after byte 376 in serialized order distinct from `nbinfo`'s in-memory
struct order). Output includes tensor dimensions and quantization, logical byte
sizes, working-pool size, SRAM use, command sizes, section offsets, operation
counts, and relocation-source inventories. Invalid UTF-8 names use replacement
characters, and unsupported NBG versions fail explicitly.

The inspector enforces disjoint nonempty sections, valid table strides, finite
positive quantization scales, in-bounds relocation tensor indices, and pool
alignment. It prints `checksum_verified: false` because full CRC verification,
relocation patching, and command-template admission run inside the native C
loader ([nbg-checksum.md](nbg-checksum.md)).

## Reference comparison and malformed-file checks

The primary format reference fixture is the SDK's
`examples/vpm_run/operator/v3/network_binary.nb` (SHA-256
`fc0d50bdc863e4dfc74eef6dad9d34655c560e759a2f426979a01c505fa9b95f`, embedded
name `ShuffleNetV2_uint8_NCHW`).

| Property | Observed value |
| --- | --- |
| File length | 964,224 bytes |
| Target and format | `0x1000003b`, `0x1001e` |
| Layers and operations | 87 layers, 125 neural-network operations, and 1 initialization operation |
| Neural command size | 192 bytes |
| Relocations | 660 records, each 40 bytes |
| Coefficient data | 892,608 bytes |
| Working pool | 1,092,352 bytes, 64-byte alignment |
| Internal SRAM use | 518,144 bytes |
| Input tensor | `UINT8`, dimensions `[224, 224, 3, 1]`, 150,528 logical bytes |
| Output tensor | `UINT8`, dimensions `[2, 1]`, 2 logical bytes |

Although the logical output is 2 bytes, `nbinfo` reports 64 bytes and the
[SDK loader trace](nbg-loader-trace.md) requests 128 bytes, which the native
assembler reproduces and rounds up to a 4 KiB page. Host comparisons against
`nbinfo` and malformed-file rejection checks are indexed in
[npu-design.jsonl](evidence/npu-design.jsonl).

## Descriptor field compatibility is a research result

Mesa's MIT-licensed
[etnaviv neural-command implementation](https://gitlab.freedesktop.org/mesa/mesa/-/blob/45b86c99242b3dbf8bdaec7d5f90084106338a63/src/gallium/drivers/etnaviv/etnaviv_ml_nn.c)
(commit `45b86c99242b3dbf8bdaec7d5f90084106338a63`, cached under
`~/.cache/sunstoneos/sources/npu/mesa-45b86c99242b3dbf8bdaec7d5f90084106338a63/`)
matches the relocation offsets of all 534 descriptor relocations in the pinned
ShuffleNetV2 fixture.

| Byte offset | Candidate meaning | Relocations |
| ---: | --- | ---: |
| 20 | Weight address, shifted right by 6 | 77 |
| 24 | Input tensor address | 125 |
| 28 | Output tensor address | 125 |
| 76 | Output circular-buffer end plus 1, shifted right by 6 | 102 |
| 84 | Input circular-buffer end plus 1, shifted right by 6 | 105 |

Because Mesa's descriptor struct is 136 bytes whereas A733 descriptors are
192 bytes (with nonzero word 35 in 77 descriptors) and A733 encodes direct
channel strides in its revision-9.2 decoder ([nbg-strides.md](nbg-strides.md)),
Mesa's struct cannot serve directly as an access-extent validator. An isolated
HAL comparison ([nbg-rings.md](nbg-rings.md)) confirmed circular-ring packing
and a transpose selector, and the native assembler checks complete encoded
rings and verifies that tensor addresses lie within their rings. Extending
admission to new operation profiles requires evidence for every address field
and prefetch span ([loader admission](designs/npu-loader-admission.md),
[command formats](hardware/npu-command-formats.md)).

## Implemented path and remaining qualification

[NPU status](status/npu.md) separates board-demonstrated capabilities from open
fault, power, operator, and workload qualification. On the host,
[`checks/os-npu-service.py`](../checks/os-npu-service.py) exercises the native
loader and public ring across a 524,520-byte two-fetch sequence with modeled
completion interrupts, and [`checks/npu-graphs-app.py`](../checks/npu-graphs-app.py)
tests `ss_npu_core()` placement across both supported IRQ routes.

### Prepare the two-fetch ReLU pair

Pin the queue producer to `ss_npu_core()` during init. On port 3-1, both
outputs matched after gated idle and on replay. The first joined job after idle
took 60.907 ms, while over two rounds a joined pair averaged 60.926 ms versus
60.884 ms for two dependent jobs, showing no speedup on this synthetic workload
([board record](evidence/npu.jsonl) `1797897496365777912-fafaa229`).

Run [`apps/npu-graphs/queue-aliases.py`](../apps/npu-graphs/queue-aliases.py)
with `--long-join --artifacts PATH --output DIR` against the reviewed graph
artifacts. Each slot repeats the same 32-byte activation state 8,192 times on
the same input and output, assembling 262,248 bytes per slot so each graph fits
in one fetch while joining both requires a forward `LINK` across the 524,280-byte
fetch boundary. Applying ReLU twice yields the same reference output.

Set `SUNSTONE_NPU_MODEL_DB=DIR/models.json` only for this image's configure,
build and board commands. A shell-wide export also redirects integration
checks away from their standard catalogue.
From the repository root, pass `-DSUNSTONE_A733_OS=ON`,
`-DSUNSTONE_APPLICATION=npu-graphs`, and
`"-DSUNSTONE_APPLICATION_npu-graphs_ROOT=$PWD/apps/npu-graphs"` to
[`tools/configure.py`](../tools/configure.py). Set
`SUNSTONE_NPU_GRAPHS_ARTIFACTS`, `SUNSTONE_NPU_GRAPHS_MODELS`, and
`SUNSTONE_APPLICATION_npu-graphs_NPU_DECLARATION` to `DIR/artifacts.json`, `DIR/list.json`, and
`DIR/npu.json`. Enable `SUNSTONE_NPU_GRAPHS_QUEUE`, set
`SUNSTONE_NPU_GRAPHS_QUEUE_DEFS` to
`NPU_GRAPHS_JOINED=1;QUEUE_JOBS=1;QUEUE_KMAX=1;JOINED_ROUNDS=2`, verify with
`queue_expectation([1], 1, joined=2)` from
[`apps/npu-graphs/host.py`](../apps/npu-graphs/host.py), and build
`sunstone-a733-os`.

To exercise a caller timeout, enable `SUNSTONE_NPU_WAKE_TIMING`, change
`JOINED_ROUNDS` to 1 and append `;NPU_GRAPHS_DRAIN=1` to the definitions.
Use `queue_expectation([1], 1, joined=1, drain=True)`. On 3-1
(`1798511252485718501-ac5c740e`), the 2 ms wait expired and the job
retained its buffers for another 59.64 ms until the IRQ. The queued
repeat expired, its dependent was cancelled and replay matched after
draining. This exercises a late completion. A missing IRQ would require
separate recovery.

In the ordinary replay test the application clears both outputs before the first joined job after a 20 ms
idle gap and again before a final replay, compares both outputs against the
reference, and requires one fence per joined submission. Confirm actual gate
and resume counts in the OS report. Because every repeated operation writes
identical bytes, output equality proves the inter-graph dependency across the
`LINK` and final writes while leaving individual repeated writes inside a slot
unobservable.

### Prepare Swish and multiplication across two fetches

Add `--graph graph-swish` to the [two-fetch recipe](#prepare-the-two-fetch-relu-pair).
The first slot runs repeated Swish and the second multiplies the linked Swish
output by `-2`. The CPU writes the constant `-2` factor while leaving the
linked tensor to the NPU.

The [reviewed graphs](../tools/npu-fixtures.json) use signed 16-bit fixed-point
codes (`INT16`), with 13 fractional bits (`Q13`) for Swish output and the first
multiplier input, and 12 fractional bits (`Q12`) for the `-2` factor and
product. For any Swish code `s`, the product code equals
`(s / 8192) * (-2) * 4096 = -s`. `queue-aliases.py` verifies that both signs
appear in the reference and rejects `-32768` because negating it would overflow
`int16`.

After idle gating and on replay, the application checks both the intermediate
Swish tensor against the pinned simulator output and the final product tensor
against its exact negation. [`checks/os-npu-service.py`](../checks/os-npu-service.py)
verifies both graphs on the host, and board results live in
[NPU status](status/npu.md).
