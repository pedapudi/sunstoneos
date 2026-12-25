# Eight CPU workers for independent recognition rows

**Status** — Implemented, host-tested, and board-measured for recorded speech. The eight-worker engine and FreeRTOS adapter live in the external Mimus checkout (`sunstoneos/apps/mimus/parallel_runtime.cc` and `parallel_runtime.h`), where eight workers are the default for native recognition. Board runs on port 3-1 and port 3-3 demonstrate eight-worker transcription across 32 warm recordings and single 512-frame clips ([CPU status](../status/mimus-cpu.md), [application acceptance](../status/mimus.md)). The design preserves the recognition model, weights, quantization, floating-point accumulation order, and text formatting.

The original two-worker engine sets `kMaxWorkers` and `ForRowRanges` to two ranges, allocates two private contexts for stateful row producers, and repairs one shared 64-byte cache-line boundary on the owner after joining both workers. Extending the runtime to eight workers expands row splitting and static worker storage while preserving private scratch ownership and serial arithmetic ordering.

## Independent row stages use up to eight workers

In eight-worker mode, the row-range splitter partitions eligible work into at most eight nonempty contiguous ranges of at least eight rows each. Every split boundary aligns all declared output buffers to 64-byte cache lines so concurrent cores never write into the same cache line (eliminating false sharing). Each range evaluates its outputs in the original serial arithmetic order. Two-worker builds retain the two-worker splitter.

- **Aligned packed AArch64 matrix products.** Use the eight-worker splitter. Each callback uses a stack-local accumulator of at most 256 floats and at most 1 KiB of residual scratch.
- **Stateful and unaligned stages.** The unaligned packed-matrix path retains two ranges and its single-row boundary repair. Fast Fourier transform (FFT) and log-mel front-end scratch arrays retain two private frame sets in the original design, and quantization producers keep two contexts with an explicit two-range bound.
- **Asynchronous pipeline.** Two-worker mode supports overlapping one asynchronous attention or handoff item on worker 1. Eight-worker mode disables asynchronous dispatch and runs those items synchronously on the owner before distributing later matrix products across all eight cores.

## Each worker owns one bounded job until acknowledgement

The FreeRTOS adapter allocates seven static worker slots. Each slot holds a 64 KiB stack, private submission queue storage, and a private completion queue, padded so adjacent slots sit on separate 64-byte cache lines. For each parallel operation, the recognition owner submits at most one job per slot, computes its own range (worker 0), and waits for every submitted slot to return the matching completion sequence number. Callback contexts, input buffers, and output buffers remain owned by the parallel call until every submitted worker joins.

Nested parallel calls are forbidden, only the bound recognition task may submit work, and the runtime uses no dynamic job allocation or work stealing. A single row-range dispatch therefore performs at most seven queue submissions and seven completion acknowledgements.

Each worker wraps its callback in the OS supervision checkpoints. A fault, stale acknowledgement, or closed session cannot fabricate a join or release borrowed buffers, and the terminal path retains unfinished work. Native progress updates occur only after the full range operation joins.

In the native A733 placement, worker 0 is the recognition owner on Cortex-A76 core 6, worker 1 runs on Cortex-A76 core 7, and workers 2 through 7 run on Cortex-A55 cores 0 through 5. Emulator builds map workers directly to cores 0 through 7. Because Cortex-A76 cores execute faster per clock than Cortex-A55 cores, the runtime benchmarks each worker with the integer dot-product kernel `MimusDotprod4x8` (and separately calibrates log-mel weights in the current external application, as documented in [CPU qualification](../status/mimus-cpu.md)) to partition ranges proportionally. Core priorities follow [mimus-os-eight-workers.md](mimus-os-eight-workers.md), keeping A55 workers at priority 2 below core OS services.

## Build selection

Configuring with `-DSUNSTONE_MIMUS_WORKERS=8` selects eight workers in the symmetric multiprocessing (SMP) engine and its linked callers, while `-DSUNSTONE_MIMUS_WORKERS=2` selects two. The capacity is a compile-time constant so all linked engine and adapter translation units agree on slot counts while keeping the `mimus_parallel_init(owner, worker)` signature unchanged. Native eight-worker OS builds run on the Cortex-A76 cluster (owner on CPU6, first worker on CPU7), and their OS integration rules live in [mimus-os-eight-workers.md](mimus-os-eight-workers.md).

## Memory and synchronization bounds

Adding six workers reserves 384 KiB of additional task stacks (458,752 bytes total across seven worker stacks versus 65,536 bytes for one worker in two-worker builds) and 5,760 bytes of additional queue and task-slot storage (6,720 bytes versus 960 bytes, well below the 16 KiB design limit). Eight-core QEMU builds also reserve one 32 KiB exception stack per core (192 KiB more than two-core builds). Producer scratch arenas and the 16 MiB inference arena do not grow.

## Qualified figures

The table below records the original software verification baseline in [mimus-eight-workers.jsonl](../evidence/mimus-eight-workers.jsonl). Current physical eight-worker recognition timings live in [mimus-cpu.md](../status/mimus-cpu.md) and [mimus.md](../status/mimus.md).

| Figure | Value | Record |
| --- | --- | --- |
| Matrix fixture, shapes with plain and residual output | 16 shapes, 141 worker jobs (two workers, 20 asynchronous) and 598 jobs (eight workers) | `mimus-eight-workers-software` |
| Eight-core QEMU recognition against the host reference | Features, log probabilities, all 222 frames, words, punctuation, capitalization, and formatted text match, with 5,067 jobs and core mask `ff` | `mimus-eight-workers-software` |
| Worker stacks and slots, eight workers | 458,752 B and 6,720 B | `mimus-eight-workers-software` |

Row-split host fixtures pass AddressSanitizer and UndefinedBehaviorSanitizer with fatal errors enabled. The FreeRTOS adapter fixture verifies complete joins before stack-context reuse, short and uneven item counts, private outputs, and higher-priority service progress on CPU0. Emulator timing establishes functional ordering and does not measure board throughput.

## Open work

1. Measure OS service latency and fault recovery under sustained eight-worker recognition alongside concurrent radio, storage, and sensor workloads.
2. Measure per-core utilization with the calibrated heterogeneous splits under representative concurrent OS service load.
