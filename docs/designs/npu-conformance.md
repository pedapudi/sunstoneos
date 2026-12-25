# Design rationale for NPU output conformance

**Status.** Host simulator conformance against independent references is implemented and host-tested. Board capture comparison against stored simulator outputs remains open.

The operational specification, command syntax, model inventory, vector plan and failure rules live in [npu-conformance.md](../npu-conformance.md). This document records the architectural constraints and trade-offs behind [tools/npu-conformance.py](../../tools/npu-conformance.py). Evidence records are in [npu-conformance.jsonl](../evidence/npu-conformance.jsonl).

## Why the SDK simulator serves as the arithmetic oracle

The Vivante revision 9.2 NPU arithmetic is proprietary, so the pinned SDK simulator inside the [host compiler image](../npu-compiler.md) is the project's arithmetic oracle. Conformance splits verification into two independent links.

- **Simulator against an independent reference (implemented).** Confirms that each compiled Network Binary Graph (NBG) built by the pinned compiler computes the expected quantized arithmetic on raw tensor codes.
- **Board against the simulator (open).** Confirms that the physical NPU, memory mappings, cache maintenance and interrupt completion reproduce those exact simulator output bytes on hardware.

Every comparison requires bit-for-bit equality. An output whose codes all sit at the integer clamp limits is marked **saturated** and excluded from arithmetic coverage because many broken computations can produce clamped values.

## Container scheduling and memory budget

Each simulator runner process (`tools/npu-conformance-runner.c`) reserves roughly 4.4 GiB of host RAM at startup regardless of graph size. Starting all five catalogue runners simultaneously peaked at 20.3 GiB.

To fit comfortably on a development workstation, the harness runs one isolated Docker container with six CPUs, no network, no devices, all Linux capabilities dropped and a 14 GiB memory limit with no swap (the measured two-lane peak plus 50%, rounded up). Inside the container, a six-process worker pool under `nice -n 10` restricts runners to **two lanes**. The longest model invocation (`shufflenet-v2-published`, about 45.5 s) runs alone in one lane while the four short models run sequentially in the second lane, leaving four slots for quantized CPU references and `nbinfo` inspection.

No result cache was implemented. The design allowed a cache only if a cold run exceeded 60 s. Measured cold runs finish in 46.0 to 46.4 s (`npu-conformance-host-run`), so every run executes all 84 simulator jobs from scratch with zero shared state or lock files.

## Cache visibility design for board captures

Board conformance must detect stale CPU cache lines on both inputs and outputs. Because the NPU runtime aligns every tensor allocation to 4 KiB pages, 64-byte offsets from the start of a tensor correspond to physical AArch64 cache lines.

- **Input cache lines.** Changing several lines at once cannot prove that every line was cleaned, because a stale line might leave the output indistinguishable from a valid mixture. For every pinned-compiler model, the job sequence therefore appends one single-line perturbation per 64-byte input line and requires its expected output to differ from the immediately preceding job.
- **Output cache lines.** Any consecutive job pair whose expected outputs differ within a 64-byte line covers that output line.

On hardware, `a733_npu_memory_publish` cleans and invalidates output buffers before a job and `a733_npu_memory_finish` invalidates them after completion. Either maintenance call hides the omission of the other. A board capture therefore detects only the loss of both output maintenance calls or an incorrect memory attribute, and establishes "no staleness observed" only for the recorded maintenance policy and runtime source hash. Individual cache-operation counts and roles are verified separately by [checks/npu-memory.c](../../checks/npu-memory.c).

## Qualified figures

| Quantity | Measured value | Evidence record |
| --- | --- | --- |
| Cold host run wall time | 46.0 s and 46.4 s | `npu-conformance-host-run` |
| Simulator jobs per cold run | 84 (24 base, 55 input-line, 5 repeats) | `npu-conformance-host-run` |
| Container memory peak | 9,308 MiB (limit 14 GiB) | `npu-conformance-host-run` |
| Cache lines covered by differing pairs | All 55 input lines and 52 output lines | `npu-conformance-host-run` |
| Simulator against independent reference | Bit-exact on every base vector of the four pinned-compiler models | `npu-conformance-references` |

## Deliberate exclusions

- **QEMU arithmetic checks.** QEMU models register transport and page-table plumbing and does not compute NPU arithmetic.
- **Host reimplementation of NPU arithmetic.** A custom software emulator would duplicate the SDK simulator and require independent qualification.
- **ShuffleNetV2 input-line sweep.** Covering all 2,352 input lines at 8.5 s per simulated job would add roughly 5.5 hours per run.
- **Unsaturating input search for ShuffleNetV2.** Its class mapping is undocumented, so no stopping rule exists.
- **Synthetic graphs for ShuffleNetV2-only layers.** Compiling a new graph containing `ConcatLayer` or `TensorCopy` would not prove that the published ShuffleNetV2 binary from an older compiler encodes those descriptors identically.
- **Dataset accuracy and host simulator timing.** Conformance verifies raw byte equality. Host simulator cycle counts do not predict board execution time.

## Open work

1. **Board capture producer and comparator.** Implement a board application that runs the canonical job order, writes `capture.json` and `output<i>.bin` files, and verifies interrupt completion and byte equality against stored simulator outputs (`npu-conformance-board-comparison`).
2. **Reference coverage for `ConcatLayer` and `TensorCopy`.** Add a pinned-compiler catalogue model that uses both layers alongside an independent reference.
