# Loading, switching, and sharing compiled NPU models at runtime

**Status.** Implemented in [`drivers/npu/a733_npu_runtime.c`](../../drivers/npu/a733_npu_runtime.c)
and [`drivers/npu/a733_npu_runtime_interim.c`](../../drivers/npu/a733_npu_runtime_interim.c),
host-tested in [`checks/os-npu-service.py`](../../checks/os-npu-service.py),
and running in the integrated OS image on both boards across ShuffleNetV2,
`conv8`, 145-graph speech recognition, 31-slot resident queues, and 20-cycle
local restarts ([NPU status](../status/npu.md)). Read-only CPU page-table
protection replacing the interim CRC-32C integrity checks remains open. Section
numbers below refer to
[docs/performance-architecture.md](../performance-architecture.md).

The Neural Processing Unit (NPU) runtime manages caller-declared model slots
sized from the application's `ss_npu_open` declaration
([NPU resources](npu-resources.md)). Each slot holds device memory for
commands, neural descriptors, coefficients, shader programs, inputs, outputs,
and working scratch. A synchronous client can switch the model loaded into its
slot between jobs, while a resident queue keeps one model resident per slot.

## Data flow and ownership

1. **Initialization.** `npu_runtime_prepare` fills every command allocation
   with `END` instruction pairs (`0x10000000`), cleans them to memory, and sets
   each slot's **END mark** (the offset past which every remaining command byte
   is already an `END` pair) to `0`.
2. **`LOAD`.** Carries a model catalogue index. The service worker accepts
   `LOAD` only when the target slot has no active job, holds the reply until
   the slot reaches `NPU_RUNTIME_READY` or refuses, and executes all writes to
   the slot's read-only region at Exception Level 1 (EL1).
3. **Graph ownership.** The OS copies every graph into kernel-owned memory
   before admission. `LOAD` assembles directly from that private copy, populates
   descriptors, coefficients, and dynamic inputs, and computes CRC-32C
   references over the resulting read-only spans.
4. **Assembly.** The native assembler builds command streams from whitelisted
   load-state templates so a graph cannot reprogram the NPU Memory Management
   Unit (MMU) or unauthorized registers. Every relocation is checked against
   its target region. Templates cover neural-network operations and shader
   operations (kind 1), while kind-3 records are refused. After assembly, the
   worker writes `END` pairs from stream end up to the previous END mark and
   updates the mark. Hardware fetches up to `524,280` bytes per segment and
   follows aligned `LINK` commands for longer streams.
5. **Job execution.** On the synchronous path, inputs are written to the slot's
   read window, `SUBMIT` transfers ownership of read and write windows to the
   device until `DONE` or `FAULT`, and outputs return to the client until the
   next `SUBMIT`, `LOAD`, or `CLOSE`. On the resident queue path, the runtime
   hands exclusive job execution to [`npu_runtime_queue.c`](../../drivers/npu/npu_runtime_queue.c)
   ([fast path](npu-fast-path.md)).

## Worker loop and completion

The runtime binds Generic Interrupt Controller (GIC) interrupt 97 through
`npu_runtime_bind_irq` (`npu_service_bind_irq`). Bulk worker steps are bounded
to fit within roughly 80–100 µs (assembling `NPU_RUNTIME_ASSEMBLY_STEP = 8`
operations per step, copying coefficients and maintaining caches in
`16 KiB` chunks, and hashing read-only checks in `32 KiB` chunks) so client
requests and interrupt notifications are never starved. Between steps, the
worker polls its request queue without blocking. When no step remains, the
worker blocks on its task notification bounded by the active job's compare-timer
deadline ([owner events](npu-owner-events.md)).

`npu_runtime_bind_irq` accepts an optional `idle_hint` flag (set to `0` in the
OS image in `apps/os/npu-irq.c` so completion comes strictly from IRQ 97 and
deadlines). When enabled in standalone checks, observing full idle
(`0x7fffffff` at `+0x004`) runs the same masked event-progress pass as an
interrupt notification without ever reading `+0x010` while unmasked.

Worker steps execute in fixed priority order.

1. Continue a post-job integrity check (`H`) already in progress.
2. Prepare the next job while the NPU is idle, run pre-trigger checks (`G`),
   and trigger hardware (followed by one pending `LOAD` step).
3. Start the post-job check (`H`) for a newly finished job and release its
   reply.
4. Prepare the next job and clear its working pool while the NPU runs.
5. Advance pending `LOAD` steps.

## Memory placement and cache policy

One parent allocation comes from the write-back cached DRAM pool aligned to
`NPU_RUNTIME_GROUP_BYTES` (2 MiB). Read-only regions (with the NPU page-table
arena), read windows, and write windows form three 2 MiB-aligned groups
separated by unmapped guard pages. The NPU page tables are built once with
read-only permissions on the read-only group and read/write permissions on
outputs and scratch. Every tensor starts on a 4 KiB boundary padded to whole
64-byte cache lines.

Because the NPU is noncoherent, [`aarch64_device_cache`](../../arch/aarch64/device_memory.c)
maintains caches explicitly with `DSB SY`. Preparation cleans inputs and cleans
and invalidates output lines so a dirty CPU cache line cannot evict over NPU
output. Completion invalidates output lines. `LOAD` cleans every read-only byte
it writes. Working-pool clearing uses `DC ZVA` after verifying `DCZID_EL0`
reports a 64-byte zero block and permits `DC ZVA`.

**Planned read-only CPU mappings.** Once platform memory management maps the
read-only and write groups read-only to applications with a private EL1 loader
alias, stray CPU writes will fault synchronously at the store instruction and
[`a733_npu_runtime_interim.c`](../../drivers/npu/a733_npu_runtime_interim.c)
can be removed.

## Interim integrity checks

Until read-only CPU mappings protect the parent allocation,
[`drivers/npu/a733_npu_runtime_interim.c`](../../drivers/npu/a733_npu_runtime_interim.c)
detects accidental CPU corruption using hardware Armv8 CRC-32C instructions
(`__builtin_arm_crc32c*`, or a table fallback on host builds).

| Check | Coverage | Historical ShuffleNetV2 cost | Replaced later by |
| --- | --- | --- | --- |
| `T` (`npu_runtime_tables_intact`) | CRC-32C of the NPU page-table arena before triggers | 20,480 bytes (0.04 ms) | Read-only CPU table mapping |
| `A` (`npu_runtime_stream_intact`) | CRC-32C of descriptors and command stream plus `END`-tail compare before each trigger | 27,056 + 521,224 bytes (1.11 ms) | Read-only CPU group mapping |
| `H` (`npu_runtime_check_step`) | Streaming CRC-32C over all five read-only spans (descriptors, command stream, descriptor padding, coefficients, dynamic inputs) before releasing `SUBMIT` | ~920,000 bytes (1.86 ms) | Read-only CPU group mapping |
| Output clean-invalidate at prepare | Clean and invalidate output cache lines | 64 bytes (< 1 µs) | Read-only CPU write-group mapping |

Because `T`, `A`, and `H` read through the CPU cache, they detect accidental
CPU writes. Device writes to the read-only group remain covered by NPU MMU
permissions. Any mismatch is a terminal retention fault because the corrupting
writer is unknown. On the resident queue path, `A` and `H` run once at
registration.

## Synchronization and latency bounds

Each client owns its slot and keeps at most one pending mailbox request,
serializing `LOAD` and `SUBMIT` without a lock. Only the worker writes the
64-byte-aligned atomic `slot->state` word, which clients read with acquire
ordering.

Let `D` be the job deadline cap, `G = T + A` the pre-trigger check time, `P`
the job and pool preparation time, `H` the post-job check time, `C` the max
step duration (100 µs), and `W = P + H + C` the worker's bulk CPU work per job.
With `S` active synchronous slots, a job starts within
`(S - 1) * (G + max(D, W)) + P + G + C`, and its held reply arrives within that
wait plus `max(D, H + C) + P + G + H + 2C`. A `LOAD` of `n` steps completes
within `n * (G + max(D, W))`.

## Failure classes

| Failure | Handling |
| --- | --- |
| `LOAD` refused (format, checksum, template, or size) | Non-fatal refusal, slot stays `NPU_RUNTIME_EMPTY` |
| `SUBMIT` refused (slot unready or bad tensor size) | Non-fatal refusal |
| Recoverable NPU MMU exception in synchronous mode | Controller runs `a733_npu_recover` (cancel, reset, re-bootstrap) and returns `NPU_SERVICE_JOB_FAULT` |
| Interim `T`, `A`, or `H` CRC mismatch, timeout, or non-MMU fault | Terminal retention of all slots and controller |

## Qualified figures

The historical two-core QEMU ShuffleNetV2 comparison against the retired
session driver lives in [npu-breadth.jsonl](../evidence/npu-breadth.jsonl).

| Quantity | Retired session driver | Runtime | Record |
| --- | --- | --- | --- |
| Requests and replies per job | 3 and 3 | 1 and 1 | `npu-breadth-emulator-counts` |
| Buffer CPU address translations per job | 3,216 | 0 | same |
| SHA-256 bytes per job | 920,616 | 0 | same |
| Cache lines maintained per job | 36,672 | 19,442 | same |
| `G`, `P`, `H`, `W` (1 slot, 494 MHz model) | — | 1.44, 5.41, 2.52, 8.22 ms | `npu-breadth-time-bounds` |

On the boards at 852 MHz, ShuffleNetV2 hardware execution takes 2.91 ms from
doorbell to IRQ 97, injected descriptor and command MMU faults recover in
about 32 ms, and the resident queue avoids per-job `T`/`A`/`H` and pool-clear
overhead entirely ([NPU status](../status/npu.md)).

## Limitations and open work

- **Read-only CPU mappings.** Map the read-only group read-only with a private
  EL1 loader alias so `a733_npu_runtime_interim.c` can be deleted.
- **Unsupported opcodes.** Kind-3 records and CPU software operations remain
  refused by the native assembler.
- **Cross-slot isolation.** Multiple slots share one NPU page-table image
  because live NPU TLB invalidation between slots is unqualified.
- **Remaining board checks.** Hardware write-permission MMU faults on read-only
  pages (in addition to already-demonstrated unmapped-address MMU faults) and
  pool-clear omission across all catalogue graphs remain open.
