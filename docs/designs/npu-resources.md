# NPU resources: declared, admitted and reserved

Status: **qualified on the board** for declarations, admission, reservation, run-time graph registration, a declared number of slots (400 on the host) with a ring of depth 64 and backpressure, tensor links after the scheduler starts, and externally supplied models ([NPU status](../status/npu.md); records in [npu-resources.jsonl](../evidence/npu-resources.jsonl)). **Open:** service priority between applications, and a pool in upper memory.

An application states what it will use of the NPU when it opens it (`ss_npu_open` with a `struct ss_npu_config`, `include/sunstone_app.h`). The operating system admits the declaration against what the NPU and the memory offer and reserves the resources at the open. An application loads graphs it hands over at run time, with no build-time list.

## Principles

1. **No count of completed jobs.** A robot submits jobs for as long as it runs. An application never fails because it has run a certain number of jobs, and the declaration sets no job count. The job counters are statistics. The OS's NPU report gives the jobs an application ran in both of its count words, and the runner's check of the report (`apps/os/npu-report.py`) refuses more jobs than selected. Whether a run did all its work is a question for the application's own receipt, which checks the count against what the application set out to do:
   - the combined CPU and NPU receipt requires 4 completed jobs, the close and overlap mask 15 (`apps/cpu-npu-concurrency/host.py`);
   - the queue study's receipt requires each in-flight limit's job count and the link pair word for word (`queue_expectation` in `apps/npu-graphs/host.py`);
   - the mimus encoder's receipt is exact only when `jobs_run` equals its 768 jobs and no job's output CRC is wrong (`sunstoneos/apps/npu-encoder/host.py` in mimus).
2. **Declare, admit, reserve.** The application declares what it keeps resident and how deep its queue is. The operating system admits it only if the declaration fits the real capacity and reserves the resources at the open. A running application cannot fail on a resource it declared, and nothing is allocated on the job path, so job latency stays deterministic.
3. **Limits come from a source.** Each fixed array or limit derives from a bound (memory, page-table entries, command space, a hardware field) or does not exist beyond memory. A compile-time array is sized from the declarations and the bound, not from a round number.
4. **Backpressure on a full ring.** When the declared in-flight depth is full, a blocking submit waits for a completion fence and a non-blocking submit returns busy (`ss_npu_queue_submit` returns 0). Neither ends the application.

## What bounds each number

| Number | Where | Bound |
| --- | --- | --- |
| Slots, clients, queue handles | Declaration and ledger | The declared slots, graphs, tensors and links size the runtime tables. The device pool holds regions and queue storage. Kernel-owned metadata holds permissions, plans and bookkeeping outside the NPU mappings. |
| Device addresses | 4 GiB NPU address space | Each slot needs four regions with guard pages. The address space can fill even when the ledger has free DRAM. |
| Ring depth | the open's `in_flight` | The ring's entries are carved with its tables at the open, `in_flight` of them (`ss_npu_queue_service_tables`); no constant bounds it. A full ring is backpressure, not a limit on what can run: a blocking submit waits for a fence and a non-blocking one returns busy. The application chooses its depth, within `in_flight`, when it opens the ring. |
| Tensors per graph | none fixed. The graph's header counts them | The header gives the input and output counts as 32-bit fields, which the decoder checks against the size of the tensor sections, so the model file bounds them. A layout's table has one entry for each tensor, the four fixed allocations and the dynamic-input allocation (`nbg_assembly_layout_entries`), is carved from the pool for the graph and the slot that holds it, and costs 12 bytes an entry, plus 24 bytes of target and about 160 of tensor record in the slot. A graph registered after prepare is bounded by the declaration: every tensor takes at least a page, so it has at most as many entries as the declared regions hold pages, and a graph with more is refused at registration. |
| Model and operation sizes | `nbg_model_open`, `npu_runtime_register` | The decoder checks the section extents in the supplied span, using the container's field widths. The model's operation section and the slot's command allocation bound its operation count. Run-time copies also fit the declaration's `graph_bytes` and kernel memory. |
| Command space | `A733_NPU_FETCH_BYTES` | The fetch field has 16 bits in units of eight bytes, for up to 524,280 bytes per fetch. Longer streams use aligned LINK commands between operations ([command formats](../hardware/npu-command-formats.md#command-segments)). For a resident graph, the slot holds the compiled stream and END padding rounded to a page. An application can declare a larger slot for run-time registration using `ss_npu_graph_command_bytes`. An absent or zero declaration keeps the legacy single-fetch reservation. |
| Synchronous submit deadline | `ss_npu_run`, `npu_service_start` | The positive caller timeout bounds the hardware job. Once the OS stops, the stop's bound also limits the time available to start it. The service leaves time for controller cancellation and restart. Thermal STOP cancels a job whose deadline would consume the stop window. If the controller never acknowledges cancellation, the service retains its buffers. |
| Pool | `construct` (`apps/os/npu.c`), at the first `ss_npu_open` | What the runtime's layout of the declaration needs (`npu_runtime_requirements_with`), taken from the ledger at the open below 4 GiB and trimmed to what the runtime places. |
| NPU virtual address space | `a733_npu_runtime.c`, `place` | 32 bits. Regions start at `0x10000000`, each followed by a guard page. |
| Page-table memory | `A733_NPU_MMU_MAX_BYTES` (4096 + 256 * 16384) | One 16 KiB leaf table per 16 MiB of device addresses a region touches, 256 at most. |
| Mapped regions, registered buffers | none fixed. `A733_NPU_MMU_MAX_BYTES` bounds the tables | The builder takes the caller's list of regions, and the memory layer's tables (`a733_npu_memory_tables_bytes`) hold the sorted buffers, their groups and the builder's list for the buffers registered: 1 + 4 for each slot. The leaf tables are the one hardware bound, the 256 directory entries of 16 MiB that a 32-bit device address selects, 4 GiB. A region outside the range or an arena over `A733_NPU_MMU_MAX_BYTES` is refused. |
| Patches | none per graph. At most the descriptor's pointer fields per operation | One NN descriptor has seven pointer fields (weights, input, output, their ends, a second input and its end: `POINTER_COUNT`, a property of the descriptor format) and one command state. The relocation writer takes any count up to the words of its destination buffer, because each destination is a distinct word. |

The vendor driver has no event, semaphore or fence identifiers that limit the count of resident graphs or queued jobs; its asynchronous ring is sized by configuration (`vpmdTASK_PARALLEL_ASYNC`).

## Declarations

The application's NPU bounds are the fields of the `struct ss_npu_config` that it passes to `ss_npu_open`:

```c
static const struct ss_npu_config npu = { .slots = 2, .in_flight = 4, .graphs = 2, .links = 1,
                                          .graph_bytes = 3145728, .tensor_bytes = 262144 };
```

- **slots** is the number of graphs that run concurrently (one command buffer and one set of regions each).
- **graphs** is the number of graphs kept resident, and `graph_bytes` bounds the size of each graph. `tensor_bytes` bounds the total of its inputs, and the total of its outputs and working memory, with each counted in whole 4 KiB pages. A graph handed over at run time is declared by its bound.
- **links** is the number of tensors that one graph passes to another without a copy.
- **in_flight** is the most jobs kept submitted and not yet completed.
- **sequences** (0 for none) is the number of joined command sequences the application may register on its ring (see "Joined command sequences" below). It needs `in_flight` above 1, because only the ring runs them.
- **pack** and **pack_bytes** (optional) name a graph pack in the application's memory (see "Graphs from the graph" below). With a pack, `graph_bytes` and `tensor_bytes` may be 0: the graphs state their own sizes.

The memory the declaration needs is computed: for each slot, the command buffer, the largest constant region, the largest input and output regions among its graphs and the staging area for the largest graph, plus the page tables for the device range these use (`npu_runtime_requirements`).

## Admission and reservation

**Where the declaration lives.** `slots`, `in_flight` and `graphs` are required (`ss_npu_open` refuses a zero); `links` and `sequences` may be 0. The first complete open records a copy of the declaration in `apps/os/npu.c`. A later open with a different declaration is refused, because the NPU is one device with one reservation.

**Checks at the open** (`os_npu_declaration_admitted` in `apps/os/npu-declaration.c`). The first failure names the resource and is left in the first-failure record as the value of a record in group NPU:

1. a declaration with nothing in it is refused as missing; there is no default;
2. slots: at least 1 (the pool and the device address space bound the rest, later in the open); an image without a queue has one client task and so exactly 1;
3. in-flight depth and graphs: at least 1;
4. the declaration against what the image links: at least the slots, graphs and links it uses.

No table has a limit of its own. Two limits remain, both later in the open: the ledger must supply the reservation within
the NPU's physical window (0x803), and the regions must fit the NPU's 32-bit device address space
(`NPU_DECLARATION_DEVICE_SPACE`).

**At the open** (`construct` in `apps/os/npu.c`, on the NPU's bootstrap task) the memory is computed from the declaration and the graphs of its pack, if any (`npu_runtime_requirements_with`). A graph that is not admissible, a device address space that the regions overflow, or a reservation that the ledger cannot supply is refused with the resource's code in the first-failure note, and the open returns -1. The pool is carved for the declared slots, the tables are built and the runtime is prepared; nothing is allocated afterwards. A queue opened deeper than the declared in-flight depth is refused at open.

[The OS constructor](../../apps/os/npu.c) uses separate allocators for
the device pool and for trusted metadata. `meta_init` connects the latter
to the ledger. `meta_allocate` takes kernel-owned chunks as needed during
construction. Both the application producer and the OS run at EL1.
The NPU cannot address those chunks through its device mappings.
[Memory model](../memory-protection.md) · [Service checks](../../checks/os-npu-service.py)

## The pool

The pool is the DRAM that the NPU runtime reserves for its slots: per slot a command allocation, a read-only region (descriptors, coefficients, dynamic input), a read region and a write region, with an unmapped page after each. The pool also holds the page tables, the bootstrap stream and the staging area. Its size follows from the declaration.

**Per-slot sizing.** When slot i holds one graph for the whole run (a queue image keeps graph i resident in slot i, `npu_runtime_bounds.per_graph`), the regions of slot i are sized from that graph alone. Otherwise every slot is sized for the largest graph, because any graph may be loaded into any slot. A graph with large scratch costs that scratch once, not in every slot. LOAD refuses a graph that does not fit the regions of its slot. A graph registered at run time needs the uniform layout, so `per_graph` and run-time capacity exclude each other. For 31 slots of add or relu the pool use is 6,291,456 bytes of 8 MiB (32,768 bytes per slot).

**Placement.** The first `ss_npu_open` takes the reservation on the NPU's bootstrap task, after the scheduler runs. The open sizes it from the runtime's own layout of the declaration (`npu_runtime_requirements_with`, a multiple of its 2 MiB groups) and takes it as held application memory (`os_memory_held_acquire`). An extent that the ledger places beyond 4 GiB is given back and the open fails (the device-width table of [unified-memory.md](unified-memory.md) gives the NPU's working limit). `npu_runtime_prepare` places the declaration from the start of that extent and records the end of its placement (`placed_bytes`); the part beyond goes back to the ledger (`npu_runtime_trim_parent`). The extent belongs to the application and is mapped read-write in its space, because the tensor and ring windows are in it. With a graph pack, the sizing admits each graph once more than prepare does; a layout takes tens of milliseconds on a Cortex-A55, and the open is not on the boot path. The OS publishes the range for the return (`apps/os/device-ranges.h`) before the NPU can write it. Two bounds apply:

- NPU side, device addresses: 32 bits from `NPU_RUNTIME_DEVICE_BASE` (`0x10000000`) with a guard page after every allocation; the total of the three groups and the guards must stay below 4 GiB (`place()` refuses otherwise). The pool size does not change the device layout.
- NPU side, physical addresses: the page-table builder maps physical addresses below 2^40 with the tables in one 4 GiB window (`a733_npu_mmu_build`), so the extent does not cross a 4 GiB boundary. The NPU's physical limit is its 40-bit width, one entry of the device-width table, so the pool may lie anywhere in DRAM.

## Graphs from the graph

The runtime takes every fact about a graph from the graph itself: tensor counts, shapes, formats and quantization through `nbg_model_tensor`, operation counts and sizes through the loader's layout. A graph needs no entry in `tools/npu-fixtures.json`, no digest and no rebuild of the operating system. The OS image links no graph. An application hands its graphs to the OS in one of two ways, and nothing hashes them:

1. **A graph pack, copied at the open.** The declaration's `pack` and `pack_bytes` name a buffer that holds the compiled graphs behind an index (`apps/os/npu-graph-index.h`, written by `tools/npu-external-pack.py`: "NMDL", a version, a count, then the offset and length of each graph), for example a file that the application read into memory with `ss_file_read`. The open (`construct` in `apps/os/npu.c`) checks the index against the declared graph count and the declared `graph_bytes`, copies each graph out of the buffer into kernel-owned memory, and prepares the runtime from the copies. Under the queue, `slots` equals `graphs` and slot `i` is sized by graph `i` alone; the synchronous service loads its one slot with each graph in turn, so that slot is sized by the largest graph of the pack. The pool is sized from the graphs: the encoder's 80 graphs lay out in 32 MiB, where the uniform bounds of a run-time registration needed 118 MiB. Nothing reads the application's buffer again after the copy; the runtime decodes and lays out only the copies, so the application may reuse its buffer once the open returns nonzero. `graph_bytes` and `tensor_bytes`, when not 0, are upper limits on what a graph may need, never sizes; a graph beyond them is refused at the open. Graph `g` of the index is model `g`, the queue's prepared entry `g`. A copy entry reads its original's coefficients from the original's slot, so it needs a slot of its own: the synchronous service refuses a pack with copies (0x816).
2. **Graphs registered at run time.** Without a pack, the declaration states the graphs and the bounds they stay within, because the reservation is made at the open, before any graph exists. The sizing then lays out no graph and needs no work memory. The reservation covers `graphs` more entries. Each model fits `graph_bytes`, the tensor budget and the command region. The optional linked constant `ss_npu_graph_command_bytes` declares the assembled stream size including LINK commands. Use the largest `command` value from `tools/npu_graph_layout.py` for the graphs the application intends to load. Prepare adds END padding and rounds to a page. The kernel checks the declared model length before copying and returns an empty metadata chunk to the ledger after failed admission. The application calls `ss_npu_register_graph(bytes, size, &index)`; `npu_runtime_register` copies the graph into kernel-owned memory, admits the copy (structure, commands, addresses), checks that its regions fit what was reserved and publishes the entry with release order. The application may reuse its buffer as soon as the call returns 1.

**A graph registered after an open with a pack.** The pool was sized exactly, so it has no room and keeps no reserve. `ss_npu_register_graph` returns -2 and `ss_npu_register_refusal()` says `SS_NPU_REGISTER_SEALED`. The alternative, a separate ledger allocation with its own NPU mapping, would add mappings to the NPU's live page tables. The NPU memory layer checks the tables against the buffer list before every job and the controller holds the image it booted with; no TLB invalidation for a table that changes while the NPU is up is qualified (`include/a733_npu_mmu.h`: "Never rebuild a live table"). Refusing by name needs no unqualified step. An application that needs graphs it cannot name at the open uses run-time registration, which reserves its capacity at the open from the declaration.

## What registration costs

The open records the number and byte size of the graphs in `npu_register`. The `npu_prepare` record measures decode, layout, metadata allocation, placement, initial buffer writes and native setup separately. At the 494 MHz boot clock, the 96-graph encoder prepared in 57.0 ms, including the graph copy. The 145-graph recognition image prepared in 62.9 ms, with 7.36 ms in native setup. The native setup checks CPU, physical and device address ranges with sorted sweeps. At queue open, the worker publishes each resident load's result and notifies the caller. The 96-graph encoder opened in 33.72 ms at a 1,794 MHz A55 clock. See the [NPU status measurements](../status/npu.md).

## Chains of graphs

A network compiled as several graphs runs as a chain: graph g takes the output of graph g - 1 as its first input. Each graph has its own fixed-point position for its input and output (16-bit dynamic fixed point), so the application rescales between two graphs: code o at position f_out becomes code round(o * 2^(f_in - f_out)) at position f_in, clamped to 16 bits. The rescale runs on the CPU (a shift per element). The chain application (`apps/npu-graphs`, `NPU_GRAPHS_CHAIN`; data region format in `chain.h`) registers a handle for every graph, submits graph after graph, rescales each output into the next input and takes one greedy token per frame of the last output. For 18 graphs of 92 frames a chain takes 24.63 ms, of which 23.19 ms is the 18 jobs with the SDK handshake and 1.10 ms the 17 rescales (`npu-resources-chain`).

## Figures

| Figure | Value | Record |
| --- | --- | --- |
| Quota-free run | 120,000 jobs in one run, whose declaration sets no job count (host) | `npu-resources-host-cases` |
| Pool use, 31 slots of add or relu | 6,291,456 of 8,388,608 bytes | this document, runtime accounting |
| 18 resident graphs, one pass | 22.75 ms | `npu-resources-external-models` |
| 18-graph chain | 24.63 ms | `npu-resources-chain` |

## Joined command sequences

A joined sequence runs several resident graphs as one NPU job with one completion. The application calls `ss_npu_queue_register_sequence(q, parts, count, &handle)` with the handles of distinct resident graphs, in execution order, before its first submit. The call returns 0 while the ring's owner task builds the sequence, then 1 with a new handle, or -1 when it is refused. A submit of that handle runs the parts in order; its fence completes once, after the last part.

- **Commands.** Each declared sequence reserves the sum of the admitted slots' command allocations. Their existing trailing padding covers the link and alignment between parts. Prepare maps that allocation read-only for the NPU, fills it with END commands and places a guard page after it. Registration copies each part's stream, relocates its internal LINKs and adds LINKs as needed between parts. It keeps each part's cache flush and stall and keeps only the final completion event. The queue verifies the parts and the joined stream against their recorded CRC-32C.
- **Tensors.** The sequence has no tensors of its own. Its jobs read and write the parts' buffers through the parts' existing mappings, so registration adds no NPU mapping. The parts' tensor groups merge into one group at registration: a submit of the sequence cleans every dirty range in the group, and none of the parts' tensors is the CPU's again until the group is acquired.
- **When.** The direct queue accepts commands only before its first job, so the ring refuses a registration after the first submit and holds submits and close while a registration is pending.
- **Limit.** The declared count bounds the sequences, and a sequence names each resident graph at most once, so it has at most `slots` parts.

On the board (port 3-3, NPU at 852 MHz and 800 mV, A55 submitting core at 1,794 MHz), two graph-relu slots linked output to input and joined into one sequence matched the reference in both outputs. Its first job ran with the second graph's input and output zeroed, so a match requires both parts in order in one job. A joined job took 10.41 µs on average over 64 jobs, against 12.17 µs for the same pair submitted as two dependent jobs (`1796748664211591031-22b42392`). With the idle power owner, a joined job that starts after the owner has gated the NPU ungates at its doorbell and matches the reference in both outputs; it took 23.38 µs, against 12.54 µs for a first joined job that started with the clocks on (`1796896511913674791-f6838835`, `1796895325701133853-24a2792a`).

## Open work

1. Measure producer turnaround and device job time for the encoder. For equal-duration jobs, an initial depth is `ceil(producer turnaround / job time) + 1`. Check wake latency and input preparation in the measured turnaround before choosing a default.
2. Order requests between applications by priority, with a bounded wait for lower priorities. Not built.
