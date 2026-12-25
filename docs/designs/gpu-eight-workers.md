# Eight inference workers with GPU recognition

The [pinned eight-worker Mimus build](../status/mimus.md) ran the 512-frame
speech recording on port 3-1 over the generic GPU compute queue, completing
336 GPU jobs with exact CPU-reference text and checksums. Because that checked
build verified every GPU sum on the CPU, its wall time exceeded CPU-only
recognition (4,834.654 ms with scalar verification and 2,662.676 ms with Arm
NEON verification, compared with 537.503 ms for eight-worker CPU-only
recognition). The 336-job receipt count in the pinned build does not separately
expose how many rows fell back to the CPU, whereas the NEON companion build
reported all 109,552 GPU rows verified with zero fallback rows.

## The engine joins GPU readout across eight workers

The speech engine comes from the external Mimus revision pinned by
[apps/mimus/source.json](../../apps/mimus/source.json), specifically
`firmware/components/asr/src/kernels.cc`, `exact_sum_readout.cc`, and
`include/mimus/asr/parallel.h`.

`HookFor` grants access to the exact-sum hook only on the FreeRTOS task that
registered it. `SetExactSumHook` records that task's
`platform::TaskIdentity()`, guaranteeing that the recognizer task owns every
GPU `Begin` and `Finish` call and that worker tasks never touch the mutable
call state in `gpu_hook.cc`.

After activation-producer workers join, `Begin` lends immutable activation
codes to the GPU. `HookedSums` computes the remaining CPU output channels via
`HookedBlocks`, invokes `Finish` on the owner task to obtain GPU sums, and
distributes floating-point read-out across up to eight workers through
synchronous `ForRowRanges`. Each worker builds private read-out arguments and
writes disjoint output rows, applying residual accumulation and elementwise
sinks on its local slice. All workers join before the next `Finish` call can
reuse the GPU sum buffer, and any non-elementwise sink runs on the owner task
after the join. Small matrices spawn fewer workers, while stateful producers,
LogMel feature scratch, and unaligned packed-row repair keep their two-context
limits. Asynchronous engine dispatch is disabled in eight-worker builds.

The application configures a one-second kick-to-timeline job deadline and a
2,000-tick queue wait. The OS supervises overall application progress
separately ([gpu-mimus-service.md](../gpu-mimus-service.md#failure-classes)).

## Fixed placement

In Mimus's eight-worker `parallel_runtime.cc`, the main recognizer task runs on
Cortex-A76 core 6 and worker 1 runs on Cortex-A76 core 7 at priority 3, while
workers 2 through 7 run on Cortex-A55 cores 0 through 5 at priority 2. The
Power Management Integrated Circuit (PMIC) service runs at priority 3 on core 0
and the USB and thermal services run at priority 4 on core 0. In the current OS
placement ([a733_smp_placement.h](../../include/a733_smp_placement.h)), core 0
is the default service core (`A733_SMP_SERVICE_CORE`), whereas the original
eight-worker Mimus fixture placed the priority-4 GPU service and IRQ 95 on
core 6 beside the priority-3 recognizer. In either layout, neither IRQ 95 nor
GPU reply ownership moves onto an inference worker task.

The main task initializes the primary Cortex-A76 pair with
`mimus_parallel_init(6, 7)`. The static placement table in
[recognition-dispatch.md](recognition-dispatch.md) still models a two-core
Cortex-A76 pair, while the six Cortex-A55 workers accelerate CPU channels and
floating-point read-out in parallel.

## Cost

Adding six worker tasks requires 393,216 bytes of stack storage and 5,760 bytes
of private queue and task-control slots. A full eight-worker parallel dispatch
adds six job messages and six completion messages over a two-worker pair using
existing queue synchronization, with zero extra GPU requests, output copies, or
device transactions. Sparse shapes dispatch only the active subset of workers.
All heaps, pools, stacks, model inputs, and GPU regions remain inside their
declared memory reservations without assuming a fixed Cortex-A76 to Cortex-A55
speed ratio.

## Qualified figures

Host emulation results are recorded in
[gpu-eight-workers.jsonl](../evidence/gpu-eight-workers.jsonl). Because the
focused fixture emulates eight homogeneous CPUs, it verifies software ordering
and memory budgets without establishing heterogeneous A55/A76 timing or
physical GPU behavior.

| Figure | Value | Record |
| --- | --- | --- |
| Worker jobs completed in the focused fixture and core mask | 56 jobs, mask 255 | `gpu-eight-workers-software` |
| Host admission outcomes and CMake/header refusals | 13 pass, 4 refused | `gpu-eight-workers-software` |
| Worker stacks and slots in native image | 458,752 B stacks, 6,720 B slots | `gpu-eight-workers-software` |
| Image growth over two-worker GPU plus CPU image | 6,336 B code, 401,440 B mutable data | `gpu-eight-workers-software` |

## Limitations and open work

- Combined GPU and Neural Processing Unit (NPU) compositions own optional
  device admission, joint asset checks, and shared provider lifecycle
  ([os-gpu-npu.md](os-gpu-npu.md)). This eight-worker GPU design admits neither
  the NPU nor live GPU performance-mode commands.
- Measure sustained GPU service latency and fault recovery alongside eight
  active inference workers and other concurrent board peripherals.
