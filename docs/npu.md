# NPU implementation and model format

SunstoneOS runs compiled Network Binary Graphs (NBGs) on the A733 NPU through
the native FreeRTOS device service. An NBG contains tensor descriptions,
operations, weights and relocation records. Relocations identify addresses
that the loader fills in after reserving device memory. The OS image links
the loader and device driver. The application supplies its graphs.
[Board results and qualification gaps](status/npu.md) are tracked separately.

## The application declares its memory and execution mode at open

The [OS build](../cmake/sunstone-os-core.cmake) links the loader, runtime,
controller, interrupt adapter and both application interfaces. At boot
`os_npu_start` registers the NPU's power-domain owner and starts tasks that
wait for the first open. The bootstrap task sizes and reserves memory after
`ss_npu_open` receives the application's declaration. It uses the
[platform providers](designs/npu-platform.md) for clocks, power and SRAM routing.
It checks the supply and operating point, then starts the controller and
installs private device page tables. Startup, synchronous restart and
new queue dispatches require fresh readings from all five thermal channels.
[Passive throttling](designs/thermal-owner-events.md) permits work while
readings remain fresh. A stop ends admission for this boot.

The [public configuration](../include/sunstone_app.h) specifies resident
slots, graph count, tensor and graph bounds, in-flight jobs, links and joined
sequences. The pool comes from the memory ledger below the 4 GiB physical
boundary. The NPU uses a separate 32-bit device address space. The runtime
reserves space for command, descriptor, coefficient and tensor regions and
places guard pages between allocations. The loader checks graph structure,
commands and relocations. It reads an OS-owned copy of the graph bytes.
Applications can supply a graph pack at open for per-graph sizing, or declare
bounds and register graphs individually after open. A pack seals the
catalogue. See [declarations and allocation](designs/npu-resources.md) and
[loader admission](designs/npu-loader-admission.md).

- **Synchronous service.** At `in_flight = 1`, `ss_npu_run` loads the selected
  model into one slot and copies logical tensors through a mailbox. Repeat
  the call with the same buffers while it is pending. The positive timeout
  in microseconds bounds the hardware job. OPEN, LOAD and CLOSE have
  separate waits. IRQ 97 normally routes to core 1 (core 0 in the
  NPU latency diagnostic) and delivers completion to the service, which
  makes outputs coherent before copying them back. A handled NPU MMU
  exception returns `-3` with invalid output and permits another job.
  `ss_npu_close` stops the device locally. A subsequent run can restart it
  and use the retained graph registration and loaded slot.
  [Lifecycle](designs/npu-lifecycle.md)
- **Resident queue.** At `in_flight > 1`, one trusted producer pinned to the
  IRQ core opens the [public ring](../include/sunstone_npu_queue.h). The
  init hook can call `ss_npu_core()` before selecting the main task's
  affinity. A main task that submits jobs must request this core explicitly.
  Opening the queue preserves the task's placement. The producer can
  alias compatible producer outputs to consumer inputs at queue open.
  The ring depth may be smaller than the declared in-flight limit. Submitting
  to an idle queue issues `svc #120` to [kick the queue](../apps/os/npu-queue.c).
  The producer runs at EL1 in the [shared address space](memory-protection.md). IRQ 97 retires the hardware job
  and starts the next eligible entry. A submit declares a positive timeout
  of at most one second for its hardware job. A full ring returns
  backpressure until the producer releases completed receipts in order.
  Before touching a tensor, the producer acquires its buffer group after
  the group's last queued use. It marks CPU writes before resubmitting.
  Releasing a receipt only returns ring capacity. CLOSE drains the ring
  and stops the device locally. The resident queue can be claimed once per
  OS lifetime. [Queue design](designs/npu-resources.md)

## A joined sequence has one completion fence

Before the first submission, the queue producer registers an ordered list
of distinct resident handles with `ss_npu_queue_register_sequence`. The owner
copies the parts' commands into reserved device-readable storage and rebases
the LINK addresses. Each part keeps its device flush and stall. The last
part emits the only completion event. A joined handle uses the parts' tensors,
and registration combines their buffer leases. The part handles remain
available for independent submission under that shared lease.

The hardware fetch field holds up to 65,535 eight-byte units, or 524,280
bytes per fetch. The current builder supports larger streams with aligned
forward LINK commands, subject to the reserved command space and device
address range. Host checks exercise the LINKs across fetch boundaries.
Board runs cover the [single-fetch join](https://github.com/pedapudi/sunstoneos/issues/15)
and the [two-fetch ReLU pair](#prepare-the-two-fetch-relu-pair).
Both resumed after idle with one completion fence per pair.
[Sequence builder](../drivers/npu/a733_npu_sequence.c) ·
[Host checks](../checks/npu-queue.c) · [Board evidence](evidence/npu.jsonl)

## The supported NPU power boundary preserves shared SRAM

The Orange Pi Zero 3W V1.2 schematic connects NPU VDD to the always-on
800 mV DCDC2 rail shared with SoC-side DRAM and the system fabric. The driver
verifies that supply and leaves its voltage unchanged. The PCK-600 domain 4
switch is separate from the regulator. The A733 manual, section 2, requires
NPU power for shared SRAM at `0x74000–0xf3fff`. The boot ROM uses that SRAM
for its stack and FEL scratch. The domain provider refuses domain 4 OFF.
The selected vendor VIP2 board configuration also leaves NPU domain cycling
disabled. [Source and sequencing](designs/npu-platform.md) ·
[ROM SRAM use](vendor-firmware/boot-rom-and-boot0.md)

The default high operating point for admitted board speed bins is 852 MHz
at 800 mV. The performance service can select the optional 492 MHz point
while the device is stopped, using the same supply. The resident queue's
power owner can gate internal clocks after 10 ms of eligible idle, when
the hardware queue is empty, the controller reports full idle and IRQ 97
is quiescent. The next doorbell resumes the
clocks before the fetch. A local stop is a different transition. It
retires the controller and interrupt, asserts local resets and restores
the CPU route to shared SRAM. Both transitions keep the domain and shared
supply powered. [Idle gating](designs/npu-idle-power-owner.md) ·
[Local stop](designs/npu-lifecycle.md)

A terminal thermal STOP closes admission. The synchronous service drains
or cancels a job within the stop window. The resident queue stops accepting
entries and waits for its active job to finish within the stop bound. The
direct queue checks completion time at the IRQ. The power owner checks for
a missing IRQ at the earlier of the job deadline and its next 10 ms alarm.
The producer wakes the owner after resuming idle clocks, even if the first
job never completes. Faults retain resources
until quiescence is established. The watchdog is the board's
last recovery mechanism for a hang, and reuse after a watchdog reset
requires the normal board recovery checks. Gate and resume timing is
measured on the board. Electrical savings, fault recovery while gated,
and repeated thermal and active-timeout recovery still need board
qualification. [Thermal and timeout design](designs/npu-owner-events.md) ·
[Watchdog](watchdog.md)

## Hardware and available driver source

| Resource | Reference value |
| --- | --- |
| Registers | Physical `0x03600000`, length `0x1000` |
| Interrupt | SPI 65, GIC interrupt ID 97, level high |
| Clocks | NPU core and parent PLL, bus, MBUS gate and AHB gate |
| Resets | NPU core, AXI and AHB |
| Power domain | PCK-600 domain 4 |
| Product ID and feature database revision | `0x1000003b` and `0x9202` |
| Feature database entry | One VIP engine, eight neural processing units, 512 KiB internal SRAM, 32-bit device virtual addresses |

The pinned board kernel supplies the Linux VIPLite 2 source under
`bsp/drivers/npu/aw_nna_vip/vip2`. Its core hardware, memory and scheduling
files offer dual MIT/GPL licensing. SunstoneOS uses native register,
memory, scheduling and interrupt code. The inspected VIPLite 2 subtree
contains no external firmware request. The platform still relies on the
pinned DDR preparation firmware. [Board kernel](https://github.com/orangepi-xunlong/linux-orangepi/tree/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f) ·
[Source record](sources.md)

## Model compilation and loading remain separate dependencies

Model compilation runs on the host using the pinned x86-64 Linux ACUITY
6.30.22 and Vivante IDE 5.11.0 package. The A733 recipe selects hardware
`v3` and runtime `v2.0`. The model packer assembles precompiled graphs and
the application supplies their bytes at run time. Building the FreeRTOS
image uses the pinned Clang/LLD toolchain. Inference runs on the NPU with
native loader and device-service code on the CPU.
[Compiler provenance, versions and licenses](npu-compiler.md)

The pinned SDK's `nbinfo` inspector, `libNBGlinker.so`, `libVIPhal.so`
and the compiler package's simulator supply host or Linux reference
evidence for the container, loader, commands and numerical outputs. The
Linux shared libraries stay outside the FreeRTOS image. The native
loader admits the supported profiles of NBG versions `0x1001e` and
`0x20000` and verifies their checksums. The older TIM-VX parser supplies
format reference material through `0x10014`. The Python inspector below
supports `0x1001e`. [SDK and reference provenance](sources.md) ·
[Native checksum handling](nbg-checksum.md)

A native compiler and development toolkit are deferred until hardware
support and performance tuning are complete.
[Issue 12](https://github.com/pedapudi/sunstoneos/issues/12)

## Structural inspection is implemented

Pass the downloaded model path to the host inspector.

```sh
python3 tools/inspect-nbg.py /path/to/network_binary.nb
```

It maps the file, checks section ranges against that span and emits JSON
from the little-endian fields of format `0x1001e`. The 592-byte header
contains 27 section descriptors after byte 376. Their serialized order differs
from the inspection executable's in-memory structure order.

The output includes tensor dimensions and quantization, logical tensor bytes,
working-pool requirements, SRAM use, command sizes, section locations,
operation counts, and relocation-source counts. Names use replacement characters
for invalid UTF-8. Other format versions fail explicitly.

The inspector checks section bounds and overlap, table strides, header counts,
relative payload ranges, tensor sizes, finite positive quantization scales,
selected operation references, relocation tensor indices, and pool alignment.
It accepts only disjoint nonempty sections. Other legitimate layouts may require
an extension supported by a compiled fixture.

The inspector reports unknown operation and relocation-source values in
its inventory. Its output reports `checksum_verified: false`. Before
hardware submission the native loader checks the checksum, resolves
relocations and admits commands against the buffer and SRAM layout.
[Checksum verifier](nbg-checksum.md)

## Reference comparison and malformed-file checks

The checked fixture is the SDK's
`examples/vpm_run/operator/v3/network_binary.nb`. Its SHA-256 is
`fc0d50bdc863e4dfc74eef6dad9d34655c560e759a2f426979a01c505fa9b95f`.
The embedded network name is `ShuffleNetV2_uint8_NCHW`.
This fixture serves as the reference for container interpretation.

| Property | Observed value |
| --- | --- |
| File length | 964,224 bytes |
| Target and format | `0x1000003b`, `0x1001e` |
| Layers and operations | 87 layers, 125 neural-network operations and one initialization operation |
| Neural command size | 192 bytes |
| Relocations | 660 records, each 40 bytes |
| Coefficient data | 892,608 bytes |
| Working pool | 1,092,352 bytes, 64-byte alignment |
| Internal SRAM use | 518,144 bytes |
| Input | UINT8, dimensions `[224, 224, 3, 1]`, 150,528 logical bytes |
| Output | UINT8, dimensions `[2, 1]`, two logical bytes |

The published inspection tool reports a 64-byte output size despite the
two-byte logical tensor. The [SDK loader trace](nbg-loader-trace.md) records a
128-byte allocation request. The native assembler reproduces that reservation
and rounds it to a 4 KiB allocation for the memory policy. Complete descriptor
access extents remain unresolved. The host inspector reports logical sizes.

The recorded host comparison checked this fixture against `nbinfo` and
rejected malformed containers. The saved checks and reference reports are
indexed in [the NPU design evidence](evidence/npu-design.jsonl).

## Descriptor field compatibility is a research result

Mesa's [neural-command implementation](https://gitlab.freedesktop.org/mesa/mesa/-/blob/45b86c99242b3dbf8bdaec7d5f90084106338a63/src/gallium/drivers/etnaviv/etnaviv_ml_nn.c)
provides a candidate field layout at revision
`45b86c99242b3dbf8bdaec7d5f90084106338a63`. Its MIT-licensed source is cached
with the original notices, download URLs, Git blob identities, and SHA-256 values
under `~/.cache/sunstoneos/sources/npu/mesa-45b86c99242b3dbf8bdaec7d5f90084106338a63/`.

All 534 descriptor relocations in the pinned A733 fixture fall at candidate
weight, tensor-address, or circular-buffer-end fields.

| Byte offset | Candidate meaning | Relocations |
| ---: | --- | ---: |
| 20 | Weight address, shifted by six | 77 |
| 24 | Input tensor address | 125 |
| 28 | Output tensor address | 125 |
| 76 | Output circular-buffer end plus one, shifted by six | 102 |
| 84 | Input circular-buffer end plus one, shifted by six | 105 |

This correspondence is an inference. Mesa's structure occupies 136 bytes.
The A733 descriptors occupy 192 bytes. Word 35 is nonzero in 77 descriptors,
beyond that structure. Mesa assigns image heights to its named Y-stride fields,
while the A733 fixture contains values resembling per-channel image area.
The first descriptor reports an input width and height of 224 but a Y-stride
value of 50,176. These differences prevent direct adoption as an access validator.
The [simulator investigation](nbg-strides.md) now identifies direct channel-stride
packing in the target's revision-9.2 decoder. It explains this difference but
does not establish complete access extents or prefetch behavior.

The [isolated HAL comparison](nbg-rings.md) confirms circular-size/end packing
and identifies a transpose selector in the 48 descriptors without coefficient
relocations. Native assembly now checks complete encoded rings and requires the
tensor address to lie within the ring. These checks do not establish actual
access extents or prefetch behavior.

The ring checks and the model loader's admission rules cover the supported
operation profiles. Extending admission to other profiles requires evidence
for every address and access extent, including prefetch. See
[loader admission](designs/npu-loader-admission.md) and the
[hardware command formats](hardware/npu-command-formats.md).

## Implemented path and remaining qualification

The [status and evidence](status/npu.md) distinguish current application
execution from the fault, power, operator and workload coverage still
needed. The [public queue check](../checks/os-npu-service.py) exercises the
native loader and ring through two submissions of a 524,520-byte sequence
with modeled completion interrupts. The [application check](../checks/npu-graphs-app.py)
runs the init hook with both supported IRQ routes. It computes ReLU and
fixed-point products on the host and uses the simulator reference for Swish.
A fixed producer core would fail one of these cases.

### Prepare the two-fetch ReLU pair

Pin the queue producer to `ss_npu_core()` during init. On port 3-1
both outputs matched after gated idle and on replay. The first joined
job after idle took 60.907 ms. Over two rounds, a joined pair averaged
60.926 ms and two dependent jobs averaged 60.884 ms. This workload
showed no speedup. [Board record](evidence/npu.jsonl)
`1797897496365777912-fafaa229`.

Run [queue-aliases.py](../apps/npu-graphs/queue-aliases.py) with
`--long-join --artifacts PATH --output DIR` using the reviewed graph artifacts.
Each slot repeats the same 32-byte activation state 8,192 times, reading the
same input and writing the same output. The loader assembles 262,248 bytes
per slot. Each graph fits in one fetch. Joining the two graphs requires a
LINK between them. ReLU applied twice gives the same reference output.

Export `SUNSTONE_NPU_MODEL_DB=DIR/models.json` before configuring the
image. From the source root, select `-DSUNSTONE_A733_OS=ON` and
`-DSUNSTONE_APPLICATION=npu-graphs`
and pass `"-DSUNSTONE_APPLICATION_npu-graphs_ROOT=$PWD/apps/npu-graphs"`
to [configure.py](../tools/configure.py). Set `SUNSTONE_NPU_GRAPHS_ARTIFACTS`,
`SUNSTONE_NPU_GRAPHS_MODELS` and `SUNSTONE_NPU_DECLARATION` to
`DIR/artifacts.json`, `DIR/list.json` and `DIR/npu.json`, respectively.
Enable `SUNSTONE_NPU_GRAPHS_QUEUE` and set `SUNSTONE_NPU_GRAPHS_QUEUE_DEFS`
to `NPU_GRAPHS_JOINED=1;QUEUE_JOBS=1;QUEUE_KMAX=1;JOINED_ROUNDS=2`
to keep the long run short. Use `queue_expectation([1], 1, joined=2)`
from the [receipt decoder](../apps/npu-graphs/host.py). Build the
`sunstone-a733-os` target.

The application clears both outputs before the first joined job after a
20 ms gap and again before a final replay. It checks both against the
original reference and requires one fence per joined submission. Confirm
the actual gate and resume counts in the OS report. Output equality checks
the inter-graph dependency and final writes. It cannot distinguish identical
repeated writes within a graph.

### Prepare Swish and multiplication across two fetches

Add `--graph graph-swish` to the [two-fetch recipe](#prepare-the-two-fetch-relu-pair).
The second slot multiplies the Swish output by −2. Both graphs repeat
their operation on unchanged inputs. The CPU writes the factor and leaves
the linked input for the NPU.

The [reviewed graphs](../tools/npu-fixtures.json) use signed 16-bit codes.
Swish and the first multiplier input have 13 fractional bits. The factor
and product have 12. For a Swish code `s`, the product code is
`(s / 8192) × (−2) × 4096 = −s`. The preparation tool requires both signs
and rejects −32768 because its negation would overflow.

After idle and on replay, the application compares the intermediate tensor
with the pinned Swish simulator output and the final tensor with its
precomputed negation. The [host queue check](../checks/os-npu-service.py)
loads both graphs and models completion. Only a board run can establish
that the NPU computes both results across the LINK.
