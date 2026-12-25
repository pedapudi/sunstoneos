# Verify eight CPU workers during NPU execution

This OS application exercises concurrent eight-core floating-point arithmetic
alongside optional Neural Processing Unit (NPU) inference through the common
application kit ([include/sunstone_app.h](../../include/sunstone_app.h)).

## Workload and overlap verification

Core 6 (main) and seven pinned priority-2 workers compute checked `float32`
16×16 General Matrix Multiplications (GEMMs, `gemm.h`). Each work unit poisons
its output buffer, reads volatile inputs, verifies every output cell against an
exact integer formula and publishes its running digest before incrementing its
completed-unit counter. `host.py` independently recomputes the expected digest
using integer arithmetic.

- **CPU control (mode 0).** Built without NPU artifacts, running CPU GEMMs
  alone.
- **Combined profile (mode 1).** Opens the NPU with `npu.json`
  (`graph_bytes = 1,048,576`, `tensor_bytes = 1,097,728` covering the
  1,093,632-byte pool and 4,096-byte output for `shufflenet-v2-published`,
  with 151,552-byte input and 917,504-byte coefficients and descriptors). At
  runtime it reads `/input/models` (packed with the `NMDL` index by
  `tools/npu-external-pack.py`) and `/input/vectors` into `ss_memory_acquire()`
  buffers, registers the graph via `ss_npu_register_graph()` and runs four
  sequential jobs. Only the reference output (at most 8 bytes) is linked into
  the image.

An OS-owned NPU observer takes counter snapshot A after the first non-idle
sample, waits for every CPU core to advance at least one GEMM unit, takes
snapshot B and requires the same job to remain busy and `RUNNING`. Each job
also requires an actual NPU interrupt and an exact output match. No new CPU
unit starts after `CPU_NPU_WORK_US` (5 s), and NPU admission reserves 2.2 s
before that cutoff. After all workers acknowledge one stop epoch, the main task
publishes a 1,728-byte receipt (`CPU_NPU_MAGIC`) or failure record
(`CPU_NPU_FAIL_MAGIC`) through `ss_finish()`.

The application rejects GPU, DMA, performance-mode, audio, radio, headset and
USB class composition. `cmake/application.cmake` enables `+fp-armv8` and
`+neon` on `main.c` only (within the existing task FP context) while keeping
`-mgeneral-regs-only` on `platform-puts.c` and OS services.

## Build and decoder commands

Configure with `tools/configure.py` using these root CMake definitions (omit
`SUNSTONE_CPU_NPU_ARTIFACTS` for the CPU control).

```text
-DSUNSTONE_A733_OS=ON
-DSUNSTONE_APPLICATION=cpu-npu-load
-DSUNSTONE_APPLICATION_cpu-npu-load_ROOT=<source>/apps/cpu-npu-concurrency
-DSUNSTONE_CPU_NPU_ARTIFACTS=<artifact-map.json>
```

Prepare the reference source and vectors region directly with `vectors.py`, or
pack the models file, build the image and freeze a matching decoder in one step
with `tools/npu-app-image.py` (which prints the `--input models=...` and
`--input vectors=...` runner arguments).

```sh
python3 apps/cpu-npu-concurrency/vectors.py \
  --artifacts <artifact-map.json> \
  --models checks/data/npu-test-model-list.json \
  --name shufflenet-v2-published \
  --output <reference.c> --region <vectors-file>

python3 tools/npu-app-image.py \
  --app apps/cpu-npu-concurrency \
  --freeze-decoder '--mode 1' \
  --define SUNSTONE_CPU_NPU_ARTIFACTS=<artifact-map.json>
```

You can also freeze a standalone decoder from a built ELF and pass it as
`--decoder` (the unfrozen decoder refuses to run, and the runner verifies its
embedded image hash before touching hardware).

```sh
python3 apps/cpu-npu-concurrency/host.py \
  --freeze-image <elf> --mode <0-or-1> --decoder-output <file>
```

## Host checks and qualification scope

- `checks/cpu-npu-concurrency.py --out <new-directory>` verifies GEMM
  arithmetic, output poisoning, observer sequencing and receipt validation with
  modeled task and device effects.
- `checks/cpu-npu-integration.py <elf> --out <new-directory>` executes the
  linked ELF under Unicorn (using `checks/os-cpu-return.py` and
  `checks/os-cpu-return-services.py`) to verify NPU close, local stop, finish
  gates and resident stop retirement.

Host checks verify software logic only. Receipt metrics report wall-clock GEMM
time (including preemption) and four trigger-to-IRQ intervals without measuring
CPU cycles or thermal margins. Physical board qualification of concurrent
CPU/NPU workloads is tracked in [docs/status/latency.md](../../docs/status/latency.md)
and [docs/status/npu.md](../../docs/status/npu.md).
