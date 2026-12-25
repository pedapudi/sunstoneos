# NPU resources declared, admitted, and reserved

**Status.** Demonstrated on both boards for resource declarations, admission,
pool reservation, runtime graph registration, resident queues (up to 400 slots
on host, 31-slot ring depth 64 with backpressure on board), runtime tensor
links, joined sequences across one and two hardware fetches, and externally
supplied graph packs ([NPU status](../status/npu.md),
[npu-resources.jsonl](../evidence/npu-resources.jsonl)). Multi-application
priority scheduling and NPU pools above 4 GiB remain open.

An application declares its Neural Processing Unit (NPU) requirements once at
open by calling `ss_npu_open` with a `struct ss_npu_config`
([`include/sunstone_app.h`](../../include/sunstone_app.h)). The OS checks the
declaration against hardware and Dynamic RAM (DRAM) limits and reserves all
required memory upfront. Graphs are supplied at run time without rebuilding the
OS image.

## Design principles

1. **No job-count quota.** An application may submit NPU jobs indefinitely
   without declaring a job count. OS counters report completed jobs as
   statistics. Individual test applications verify expected counts in their own
   receipts (for example, 4 overlapped jobs in
   `apps/cpu-npu-concurrency/host.py`, sweep totals in
   `apps/npu-graphs/host.py`, or 768 encoder jobs in the Mimus encoder test).
2. **Declare, admit, reserve.** The application declares resident slot count,
   graph count, tensor bounds, links, joined sequences, and in-flight depth at
   open. The OS verifies that the declaration fits DRAM and the 32-bit device
   address space and reserves all tables and device pools upfront. No dynamic
   allocation runs on the job submission path, keeping job latency predictable.
3. **Bounds come from hardware or memory.** Every remaining limit comes from a
   hardware field width, page-table geometry, or available memory.
4. **Explicit backpressure on a full ring.** Calling `ss_npu_queue_submit`
   ([`include/sunstone_npu_queue.h`](../../include/sunstone_npu_queue.h)) on a
   full ring returns `0` so the producer releases a completed receipt or
   collects a pending sequence registration before retrying. Invalid arguments
   always return `SS_NPU_QUEUE_INVALID` (`-2`), even when the ring is full.

## Bounds and where they come from

| Resource | Where enforced | Governing bound |
| --- | --- | --- |
| Resident job timeout | `ss_npu_queue_submit` | `1` to `1,000,000` µs (`SS_NPU_QUEUE_TIMEOUT_MAX_US`). All fetches of a joined sequence share this deadline |
| Synchronous job timeout | `ss_npu_run`, `npu_service_start` | Any positive caller timeout in microseconds, bounded further by `os_stop_deadline_us` once an OS stop begins |
| Slots, clients, queue handles | Declaration and memory ledger | Sized from `slots`, `graphs`, `links`, `sequences`, and `in_flight`. Device buffers come from the NPU pool while privileged bookkeeping comes from kernel-owned ledger chunks outside NPU mappings |
| Device virtual addresses | `a733_npu_runtime.c` (`place`) | 32-bit NPU address space starting at `NPU_RUNTIME_DEVICE_BASE` (`0x10000000`). Each slot requires four regions with an unmapped 4 KiB guard page after each |
| Ring depth | `ss_npu_queue_open` | Bounded by the declared `in_flight` count (`ss_npu_queue_service_tables`). A full ring returns backpressure |
| Tensors per graph | `nbg_model_open`, `nbg_assembly` | 32-bit header counts verified against section byte lengths. Runtime-registered graphs must fit within the declared `tensor_bytes` page budget |
| Model and operation sizes | `nbg_model_open`, `npu_runtime_register` | Bounded by container section extents, the declared `graph_bytes`, kernel metadata memory, and slot command capacity |
| Command stream length | `A733_NPU_FETCH_BYTES` (`524,280` bytes) | Hardware fetch count holds 16 bits of 8-byte units per fetch. Longer streams chain segments with 64-byte-aligned forward `LINK` commands ([command formats](../hardware/npu-command-formats.md#command-segments)). Applications registering graphs at run time can override the default single-fetch slot size by defining `ss_npu_graph_command_bytes` |
| NPU pool | `construct` in `apps/os/npu.c` | Computed by `npu_runtime_requirements_with` on first `ss_npu_open`, acquired from the memory ledger below 4 GiB |
| NPU page-table arena | `A733_NPU_MMU_MAX_BYTES` (`4,198,400` bytes) | One 4 KiB directory plus up to 256 leaf tables of 16 KiB each (one per 16 MiB virtual block touched) |
| Registered buffers | `a733_npu_memory_tables_bytes` | Unbounded array sized for `1 + 4 * slots` plus sequence buffers, bounded only by memory and `A733_NPU_MMU_MAX_BYTES` |
| Descriptor relocations | `nbg_relocation.c` | Seven pointer fields per neural descriptor plus command state pointers, bounded by destination buffer length |

The vendor Linux VIPLite 2 driver likewise imposes no fixed event or fence cap
on resident graphs or queued jobs.

## Declarations

An application declares its NPU bounds in `struct ss_npu_config` and passes it
to `ss_npu_open`.

```c
static const struct ss_npu_config npu = {
    .slots = 2,
    .in_flight = 4,
    .graphs = 2,
    .links = 1,
    .graph_bytes = 3145728,
    .tensor_bytes = 262144,
};
```

- **`slots`.** Number of graphs loaded at once (`1` for synchronous
  `ss_npu_run`, or one per resident graph for the queue).
- **`in_flight`.** Maximum queued jobs (`1` selects the synchronous service,
  values greater than `1` select the resident queue).
- **`graphs`.** Maximum number of graphs registered in the catalogue.
- **`graph_bytes` and `tensor_bytes`.** Upper bounds on one compiled graph's
  length and on its input or output-plus-working-pool page totals (each tensor
  rounded up to 4 KiB pages). Both may be `0` when supplying a graph pack.
- **`links`.** Number of zero-copy tensor edges between resident graphs
  (resident queue only).
- **`sequences`.** Number of joined command sequences registered via
  `ss_npu_queue_register_sequence` (resident queue only).
- **`pack` and `pack_bytes`.** Optional pointer and byte length of a graph pack
  in application memory.

## Admission and reservation

`slots`, `in_flight`, and `graphs` must all be at least `1`. `links` and
`sequences` may be `0`. The first successful `ss_npu_open` saves a copy of the
declaration in `apps/os/npu.c`, and any subsequent open with a different
declaration is refused because the NPU is one shared device.

`os_npu_declaration_admitted` in
[`apps/os/npu-declaration.c`](../../apps/os/npu-declaration.c) validates the
declaration and records the first refusal code in the NPU failure note.

1. An all-zero declaration is refused (`NPU_DECLARATION_MISSING`).
2. Synchronous mode (`in_flight == 1`) requires `slots == 1` and
   `sequences == 0`.
3. Resident queue mode (`in_flight > 1`) requires `links` to cover any constant
   `ss_npu_queue_edges` linked into the image.
4. Later in `construct` (`apps/os/npu.c`), the bootstrap task computes exact
   requirements with `npu_runtime_requirements_with`, verifies every packed
   graph, verifies that all regions fit the 32-bit device address space
   (`NPU_DECLARATION_DEVICE_SPACE`), and acquires the device pool from the
   memory ledger below 4 GiB. Any refusal returns `-1` from `ss_npu_open`.

Trusted metadata (service tables, edge tables, graph copies, and controller
command records) comes from kernel-owned ledger chunks via `meta_allocate` in
`apps/os/npu.c` and is never mapped into the NPU Memory Management Unit (MMU).
Shared ring and tensor windows live in the NPU pool
([memory protection](../memory-protection.md),
[service checks](../../checks/os-npu-service.py)).

## The pool

The NPU pool is the contiguous DRAM allocation holding all device-visible
buffers. It contains the page-table arena, the bootstrap stream, the staging
area, and for each slot a command allocation, read-only region (descriptors,
coefficients, dynamic inputs), read region (inputs), and write region (outputs
and scratch), with an unmapped 4 KiB guard page after each region.

**Per-slot sizing.** When a resident queue opens with a graph pack
(`per_graph = 1`), slot `i` holds graph `i` for the entire boot and is sized
strictly from graph `i`. A graph with a large working pool pays for that pool
only in its own slot. When registering graphs at run time (`per_graph = 0`),
every slot uses uniform sizing derived from `graph_bytes`, `tensor_bytes`, and
`ss_npu_graph_command_bytes` (defaulting to one 524,288-byte fetch page span if
unset). For 31 resident slots of `add` or `relu`, pool usage is 6,291,456 bytes
inside an 8 MiB allocation (32,768 bytes per slot plus shared tables and
alignment).

**Placement and alignment.** Both the pool base and size must align to
`NPU_RUNTIME_GROUP_BYTES` (2 MiB), requested through `os_memory_device_acquire`
under the NPU's 4 GiB physical placement limit ([unified memory](unified-memory.md)).
After placing all regions, `npu_runtime_trim_parent` records the exact used
extent (`placed_bytes`). The page tables themselves use 40-bit physical
addresses and must stay within one 4 GiB physical window.

## Supplying graphs at open or run time

The runtime reads every tensor dimension, data type, quantization parameter,
and buffer requirement directly from each compiled Network Binary Graph (NBG).
No graph is linked into the OS core and no build-time fixture list is required.

1. **Graph pack at open.** Setting `pack` and `pack_bytes` passes a packed
   buffer built by `tools/npu-external-pack.py` (magic `"NMDL"`, version,
   graph count, and per-graph offset and length table in
   `apps/os/npu-graph-index.h`). `construct` validates the index, copies each
   graph into kernel-owned memory, and prepares the runtime from those copies
   so the application can reuse its buffer once `ss_npu_open` returns nonzero.
   Because per-graph sizing matches each graph individually, the 80-graph
   encoder pack fits in 32 MiB instead of the 118 MiB required by uniform
   bounds. Deduplicated weight-sharing copy entries require `per_graph` queue
   slots and are refused in synchronous mode (`0x816`).
2. **Runtime graph registration.** Leaving `pack` null reserves capacity for
   `graphs` runtime registrations bounded by `graph_bytes`, `tensor_bytes`, and
   `ss_npu_graph_command_bytes` (sized from the largest `command` entry in
   `tools/npu_graph_layout.py`). Calling
   `ss_npu_register_graph(bytes, size, &index)` copies the graph into kernel
   memory, validates structure, commands, and relocations, verifies fit against
   the reserved slot bounds, and publishes the entry with release ordering. An
   empty metadata chunk from a rejected registration is returned to the ledger.

Opening with a graph pack seals the catalogue. Calling `ss_npu_register_graph`
afterward returns `-2` with `ss_npu_register_refusal() == SS_NPU_REGISTER_SEALED`,
because adding new buffers would require rebuilding live NPU page tables
without a qualified live Translation Lookaside Buffer (TLB) invalidation path
([`include/a733_npu_mmu.h`](../../include/a733_npu_mmu.h)).

## Registration and preparation costs

`npu_register` records the registered graph count and byte total, and
`npu_prepare` breaks preparation into decode, layout, carve, placement, buffer
fill, and native setup. At the 494 MHz boot clock, the 96-graph encoder
prepared in 57.0 ms including graph copies, and the 145-graph recognition pack
prepared in 62.9 ms with 7.36 ms in native setup. At the 1,794 MHz A55 clock,
the 96-graph encoder opened its queue in 33.72 ms ([NPU status](../status/npu.md)).

## Chaining graphs with fixed-point rescaling

When a neural network spans multiple compiled graphs, graph `g` consumes graph
`g - 1`'s output as its first input. Because each graph can carry its own
16-bit dynamic fixed-point position, the CPU rescales between graphs when
formats differ by converting code `o` at fractional position `f_out` to
`round(o * 2^(f_in - f_out))` clamped to signed 16 bits. In the 18-graph
92-frame chain test (`apps/npu-graphs`, `NPU_GRAPHS_CHAIN`), one pass took
24.63 ms total, comprising 23.19 ms across 18 jobs and 1.10 ms across 17 CPU
rescales (`npu-resources-chain`).

## Figures

| Figure | Value | Record |
| --- | --- | --- |
| Quota-free run without declared job count (host) | 120,000 jobs | `npu-resources-host-cases` |
| Pool usage for 31 resident `add` or `relu` slots | 6,291,456 of 8,388,608 bytes | Runtime accounting |
| 18 resident graphs, one pass | 22.75 ms | `npu-resources-external-models` |
| 18-graph rescaled chain | 24.63 ms | `npu-resources-chain` |

## Joined command sequences

A joined sequence executes an ordered list of distinct resident graphs as a
single NPU hardware job with one completion fence. Before the first submission,
the producer calls `ss_npu_queue_register_sequence(q, parts, count, &handle)`,
repeating while it returns `0` until it returns `1` (handle ready) or `-1`
(refused).

- **Command storage and multi-fetch linking.** Each declared sequence reserves
  the sum of the admitted slots' command allocations, mapped read-only to the
  NPU with `END` padding and a trailing guard page. Registration
  ([`drivers/npu/a733_npu_sequence.c`](../../drivers/npu/a733_npu_sequence.c))
  copies each part's stream, rebases internal forward `LINK` commands, inserts
  64-byte-aligned forward `LINK` commands across `524,280`-byte hardware fetch
  boundaries as needed, preserves each part's device cache flush and stall, and
  emits only the final completion event and `END`. Both the parts and the
  joined stream are checked against CRC-32C references.
- **Tensors and lease merging.** A joined handle owns no tensors of its own.
  Callers access tensors through the part handles. Registration merges the
  parts' buffer-lease groups so submitting the sequence cleans all dirty ranges
  in the merged group and prevents CPU access until the merged group is
  acquired.
- **Timing and limits.** Sequences must be registered before the first
  submission, and submissions and `CLOSE` wait while a registration is pending.
  At most `sequences` joined handles can be registered, each listing at most
  `slots` distinct resident graphs.

On port 3-3 (852 MHz NPU, 800 mV, 1,794 MHz A55), two linked `relu` graphs
joined into one single-fetch sequence averaged 10.41 µs per job versus
12.17 µs as two dependent jobs (`1796748664211591031-22b42392`), and
10.365 µs versus 12.184 µs in `1796954447746298538-647795e8`. With idle clock
gating enabled, a joined job after a 20 ms idle gap ungated at the doorbell and
completed in 23.38 µs versus 12.54 µs warm (`1796896511913674791-f6838835`). On
port 3-1, both the two-fetch ReLU pair (`1797897496365777912-fafaa229`) and the
two-fetch Swish-plus-multiply pair (`1797921040770381976-cdcac335`) verified
exact outputs across the 524,280-byte fetch boundary under one fence after idle
gating and replay.

## Open work

1. Measure producer turnaround and per-job hardware time for the full speech
   encoder to derive default queue depths (`ceil(producer turnaround / job time) + 1`).
2. Add priority ordering across multiple client applications with bounded wait
   for lower-priority callers, and evaluate NPU pool placement in upper memory
   above 4 GiB.
