# Independent raw GPU contexts

`gpu-contexts` tests dynamic multi-context lifecycle, cross-context output
overlap protection, and batched multi-dispatch submissions over the raw
SunstoneOS GPU compute queue ([gpu_queue.h](../../include/gpu_queue.h)).

## Workload and checks

The application acquires one shared input allocation and one shared output
allocation through `ss_memory_acquire` and opens a primary context followed by
a dynamically attached secondary context. By default, both contexts run the
65-element 32-bit vector-addition shader from
[queue-add](../queue-add/README.md), and each context starts its own hardware
firmware timeline fence at 1.

1. **Cross-context write overlap refusal.** The primary context submits a job
   writing output offset 0 and holds that fence uncollected. Submitting a job
   on the secondary context targeting the same output range must return
   `GPU_QUEUE_BUSY`.
2. **Independent execution and out-of-order collection.** The secondary context
   submits to output offset 1,024. The application collects the secondary fence
   first, then the primary fence, and checks all 65 output sums from both jobs.
3. **Context destruction and replacement.** The application closes the
   secondary context and creates a replacement context. Submitting to the
   retired handle must return `GPU_QUEUE_REFUSED`, while the replacement
   completes a third verified job.
4. **Batched two-dispatch KICK.** The application rewrites both input regions
   and submits two jobs on the primary context through `gpu_queue_submit_batch`
   using one firmware KICK, verifies every output word from both dispatches,
   and closes the replacement context.
5. **Priority under contention.** The primary context submits a normal grid
   of 65,536 workgroups. Two new contexts each submit 32,768 groups with
   one outstanding job apiece. The first pair uses low then high priority.
   The application recreates both contexts with priorities reversed and
   repeats the three submissions. Only the first 65 lanes of each grid
   access the vectors. The remaining lanes execute the shader's bounds check.

The default retirement receipt counts 11 jobs with 715 verified sums.
The host requires all three kick-to-completion intervals in each round to
exceed the elapsed time for all three submissions. This establishes that
all three jobs were outstanding together. The decoder reports completion
order only when adjacent durations differ by more than the submission
window. Otherwise it reports a null order. High finishing ahead of low
in both rounds supports a priority preference for this workload.
The timestamps measure timeline observation. They cannot establish
preemption or simultaneous execution.

## Build and run

Configure with `SUNSTONE_A733_OS=ON` and `SUNSTONE_APPLICATION=gpu-contexts`,
then build `sunstone-a733-os-gpu-contexts`. Decode the 128-byte result with
`apps/gpu-contexts/host.py`. The application runs on Cortex-A55 core 2, needs
no input files, starts the GPU on its first queue call, and sets one-second
timeouts on collection and context management. Allow 40 seconds for execution and 5 seconds
for verified Boot ROM return.

## Optional write-back cache publication check

This variant stops after step 4 and returns five jobs in a 72-byte result.
To verify that a batched dispatch publishes its first output before the second
dispatch in the same KICK finishes, compile [writeback.cl](writeback.cl) into a
directory containing `program.h` and configure with
`SUNSTONE_GPU_CONTEXTS_WRITEBACK_PROGRAM=<dir>` (which defines
`GPU_CONTEXTS_WRITEBACK=1` and sets `PROBE_ROUNDS = 1 << 19` on the second
job).

Compile `writeback.cl` with `tools/gpu-program-compile.py` under profile 3
using `--session`, `--queue-program`, `--inline-arguments`, and
`--predicated-cf` against a diagnostic Mesa `86c7176d` compiler that selects
`PCO_MCU_CACHE_MODE_ST_LAZY_WRITE_BACK` for unqualified raw Direct Memory
Access (DMA) stores (the production compiler emits write-through stores). In
this mode, the second job executes a register-only recurrence loop over the
same small data footprint, and the application checks the first job's output
while confirming the second job's fence is still pending before verifying the
second output.

Port 3-1 board results for both default multi-context execution and batched
publication are recorded in [gpu-compute-queue.jsonl](../../docs/evidence/gpu-compute-queue.jsonl)
and [gpu-slc-coherence.jsonl](../../docs/evidence/gpu-slc-coherence.jsonl).
