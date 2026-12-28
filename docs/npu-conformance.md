# NPU output conformance with the SDK simulator

The host conformance harness is **implemented and passing**. For each catalogued model in [npu-conformance-references.json](../tools/npu-conformance-references.json), [npu-conformance.py](../tools/npu-conformance.py) runs a deterministic sequence of input vectors through the pinned SDK simulator of the A733 neural processing unit (NPU, Vivante revision 9.2 engine pinned in [npu-compiler.md](npu-compiler.md)) and compares every output byte with an independent reference. All four models built by the pinned compiler match their references bit for bit on every vector. Comparing board output against the stored simulator output remains **pending** because no board capture producer writes the capture format yet.

The harness verifies every pinned input file on the host, then starts one isolated Docker container from the compiler image with no network and no device access. Inside the container it compiles and runs [npu-conformance-runner.c](../tools/npu-conformance-runner.c). [The conformance design](designs/npu-conformance.md) explains the vector selection, isolation choices, and resource budgets. The harness never contacts USB devices or the board.

## Running the harness

The compiler image pinned in [npu-compiler.lock.json](../tools/npu-compiler.lock.json) must be loaded in Docker, and all pinned files must exist under `~/.cache/sunstoneos` (or `SUNSTONE_CACHE`). Pass a new output directory path to the runner.

```sh
PYTHONDONTWRITEBYTECODE=1 ~/.cache/sunstoneos/venv/bin/python \
    tools/npu-conformance.py run ~/.cache/sunstoneos/build/npu-conformance/RUN
```

The command prints each model status and exits with code 0 only when every model passes. `RUN/report.json` holds the full machine-readable verdict. The host keeps the report and container log after success. On failure,
`RUN/work/` also holds the staged inputs, job files and reference dumps.

The [offline launcher](../tools/npu_container.py) starts the simulator as
the invoking user with six CPUs and a 14 GiB memory limit with swap disabled.
It mounts staged inputs read-only and restricts `RUN` to its owner.

The five graphs and base inputs share the board session fixtures under
`inputs/npu-board`. Keep the compiler reference files under `inputs/npu-conformance`.
[The reference list](../tools/npu-conformance-references.json) pins each file.
Use the [fixture pipelines](npu-compiler.md#deterministic-convolution-and-variant-fixtures)
for the convolution models. The linear fixture uses the generator at `9985d1579`,
the benchmark base model, and `encoder.layers.0.self_attn.linear_q`.
Only the metadata hash changed when regenerating it. The weight codes, scales,
bias, quantization file, graph and input bytes still match their original pins.

## Models and references

The harness tests five models listed in [npu-conformance-references.json](../tools/npu-conformance-references.json), each drawn from [npu-fixtures.json](../tools/npu-fixtures.json). The catalogue entry `conv12` has no reference entry and is excluded.

| Model | Tensor types | Reference | Pinned files |
| --- | --- | --- | --- |
| 8×8 convolution (`conv8`) | UINT8 | Compiler quantized CPU inference | Imported model JSON and data, quantize file, input description |
| Two convolutions (`dual-u8`) | UINT8 | Compiler quantized CPU inference | As above |
| Same graph, INT8 (`dual-i8`) | INT8 | Compiler quantized CPU inference | As above |
| mimus query projection (`linear-i16-per-row`) | INT16 | Exact integer accumulator, int32 bias, one rounding to INT16 | Weight codes (`w.i8`), weight scales (`ws.f32`), bias (`bias.f32`), study metadata (`meta.json`), quantize file |
| Published ShuffleNetV2 (`shufflenet-v2-published`) | UINT8 | None | None |

- **Compiler quantized CPU inference.** For each base vector, the harness converts raw integer codes to floats using the catalogue scale and zero point, runs the compiler's quantized CPU inference, and requires the compiler's quantized input dump to equal the raw vector. The scale, zero point, data type, and shape in the pinned quantize and input-description files must match the catalogue.
- **INT32 bias.** [The dense reference](../tools/npu-conformance.py) uses an integer dot product and bias in accumulator units. For bias, round the scale product and the quotient separately to binary32 before rounding to an integer. For the channel multiplier, round only the final ratio to binary32. Multiply the biased sum by that multiplier and round to nearest with ties to even. The distinction matters at row 3, column 54 of the seeded input. The unrounded ratio predicts −10,306 and the simulator gives −10,307.
- **Published ShuffleNetV2.** An external compiler produced this binary and no source model or quantize file exists. The harness runs it through the simulator and records its outputs, supporting repeatability checks without an arithmetic reference.

For every model's catalogued input vector, the simulator output must also match the output identity stored in [npu-fixtures.json](../tools/npu-fixtures.json). For `linear-i16-per-row`, that vector is the saved input from the linear-layer study.

## Vectors, cache-line coverage, and job order

Each model receives up to five base vectors of raw tensor codes in fixed order.

1. The catalogued reference input.
2. Every code set to the input zero point.
3. Every code set to the tensor type minimum.
4. Every code set to the tensor type maximum.
5. Deterministic seeded bytes.

Duplicate base vectors run once. Because ShuffleNetV2 has an input zero point equal to its minimum code (0), it runs four base vectors.

Seeded bytes come from SHA-256 in counter mode. Block `i` is the digest of the model name, a zero byte, the decimal vector index, a zero byte, and `i` as an 8-byte little-endian integer. The seeded base vector uses index 4. Input-line vectors use index 5, followed by the decimal line index and a zero byte.

Each of the four pinned-compiler models then runs one input-line vector for every 64-byte cache line of every input tensor. Each vector equals the previous job's input except in its target 64-byte line, which receives new seeded bytes starting from the seeded base vector. Because the native NPU runtime aligns allocations to 4 KiB pages, 64-byte lines counted from byte 0 of a tensor match physical AArch64 cache lines. The four models require 55 input-line vectors in total (3 for `conv8`, 4 each for `dual-u8` and `dual-i8`, and 44 for `linear-i16-per-row`).

The final job of each model repeats one base vector and requires the repeated output to match and remain unsaturated, detecting nondeterminism. The four compiler models repeat the seeded vector. ShuffleNetV2 repeats the maximum vector because its seeded output `[255, 0]` sits at the UINT8 clamp limits.

Before every job, [npu-conformance-runner.c](../tools/npu-conformance-runner.c) fills each output tensor with `0x5a` so an unwritten output cannot pass by retaining bytes from the prior job. After each job, the runner reads back every input tensor and verifies that it still equals the submitted vector.

The **board job order** is base vectors, then input-line vectors, then the repeat. Any consecutive pair with equal expected outputs is flagged in `report.json` (none occur in the recorded run). Per-line cache coverage requires two conditions.

- **Input line.** Covered when its input-line job produces an expected output different from the immediately preceding job. If only that cache line were stale on the board, the NPU would read the previous vector and return the previous output.
- **Output line.** Covered when some consecutive pair of jobs produces expected outputs that differ within that 64-byte output line, so a stale cache line would still hold the previous job's bytes.

Any uncovered input or output line in a pinned-compiler model fails the run.

## Host results and operator coverage

The recorded host run used the files pinned at this revision. Every output comparison requires exact byte equality with zero tolerance.

| Model | Jobs | Base vectors | Differing codes | Unsaturated base vectors | Input / output lines covered | First job | Later jobs, mean / maximum | Runner start-up and release |
| --- | ---: | ---: | ---: | ---: | --- | ---: | ---: | ---: |
| `conv8` | 9 | 5 | 0 | 5 | 3 of 3 / 2 of 2 | 2.6 ms | 0.8 ms / 1.0 ms | 2.0 s |
| `dual-u8` | 10 | 5 | 0 | 5 | 4 of 4 / 3 of 3 | 1.0 ms | 0.4 ms / 0.5 ms | 2.8 s |
| `dual-i8` | 10 | 5 | 0 | 5 | 4 of 4 / 3 of 3 | 2.9 ms | 0.7 ms / 1.1 ms | 2.0 s |
| `linear-i16-per-row` | 50 | 5 | 0 | 5 | 44 of 44 / 44 of 44 | 17 ms | 17 ms / 97 ms | 2.3 s |
| ShuffleNetV2 | 5 | 4 | no reference | 1 | not planned | 9.4 s | 8.50 s / 8.56 s | 2.4 s |

The runner's first `RunGraph` call completes graph preparation, so first-job latency is reported separately from later jobs (graph setup and verification before the first call take 5 to 6 ms). Runner start-up and release equals wall time minus all measured in-runner timings.

- **mimus query projection.** The exact int32-bias rule matches all 1,408 INT16 output codes on every base vector, including inputs pinned to the INT16 limits.
- **ShuffleNetV2.** Outputs are `[0, 255]` on the catalogued input, `[255, 0]` on zero and seeded inputs, and `[251, 5]` on the maximum input and its repeat. Because `[251, 5]` is unsaturated, a board capture of that vector tests unclamped execution across ShuffleNetV2's layers.

The pinned SDK inspector `nbinfo` 2.0.0.b7fb7b62 extracts the layer table of all five binaries, including ShuffleNetV2's format `0x1001e`.

| Model | Hardware layers | Operation kinds |
| --- | --- | --- |
| `conv8`, `dual-u8`, `dual-i8` | ConvolutionReluPoolingLayer2 | Init, NN |
| `linear-i16-per-row` | ConvolutionReluPoolingLayer2, TensorTranspose | Init, NN, NT |
| ShuffleNetV2 | ConcatLayer, ConvolutionReluPoolingLayer2, TensorCopy, TensorTranspose | Init, NN |

Simulator-versus-reference checks cover `ConvolutionReluPoolingLayer2` and `TensorTranspose` across UINT8, INT8, and INT16 tensors. `ConcatLayer` and `TensorCopy` appear only in ShuffleNetV2 and currently have no reference model.

## Execution cost and failure handling

One Docker container runs per invocation with a pool of at most six worker processes under `nice -n 10`. Each runner process executes all jobs for one model on a single prepared graph using `VSIMULATOR_CONFIG=VIP9000NANODI_PLUS_PID0X1000003B` and `VSIMULATOR_SHADER_CORE_COUNT=1`. Because every runner process consumes about 4.4 GiB from start-up regardless of graph size, the harness runs at most two runners concurrently in two lanes. The slowest expected model (`shufflenet-v2-published`, 45.8 to 46.4 s) takes one lane alone while the four short models (about 10 s combined) run sequentially in the second lane, leaving four slots for the 15 compiler inferences (1.7 to 1.9 s each) and inspector calls.

The baseline in the table below is a single invocation of [npu-conv-pipeline.sh](../tools/npu-conv-pipeline.sh) (13.9 s) or [npu-dual-pipeline.sh](../tools/npu-dual-pipeline.sh) (13.0 s) on six CPUs in the same image.

| Measure | Fixture pipeline, per invocation | Conformance run | Budget |
| --- | --- | --- | --- |
| Simulator jobs | 1 | 84 (24 base, 55 input-line, 5 repeats) | At most 25, 55, and 5 |
| Runner builds | 1 | 5 | One per model |
| Runner invocations | 1 | 5 (at most 2 concurrent) | One per model |
| Compiler commands | 6 | 15 quantized inferences | At most 15 |
| Peak concurrent processes | 1 | 6 | At most 6 |
| Container starts | 1 | 1 | 1 |
| Container memory peak | Not measured | 9.1 GiB (9,277 to 9,297 MiB) | Under 14 GiB limit |
| Wall time | 13.0 to 13.9 s | 46.2 to 46.8 s | Recorded, no budget |

The 14 GiB limit equals 1.5 times the unthrottled measurement peak (9,301 MiB), rounded up to whole GiB. Running all five runners concurrently previously peaked at 20.3 GiB with wall times of 47.1 to 47.7 s. The harness keeps no result cache because cold runs complete well under 60 s, so every run is independent and needs no cache lock.

A run fails on any runner, reference, or inspector error or timeout, a wrong output size, an input read-back mismatch, a missing or modified pinned file, a nondeterministic or saturated repeat, a mismatch against the catalogue output identity, any differing output code, or any uncovered cache line in a pinned-compiler model. Failing comparisons report the differing code count, up to 16 differing positions, and the maximum code difference per output.

Per-step time limits bound every phase.

- **Runner build.** 120 s per model.
- **Compiler inference.** 120 s per vector.
- **Inspector.** 60 s per model.
- **Runner invocation.** One-vector pipeline limit (120 s for convolution graphs, 600 s for `linear-i16-per-row` and ShuffleNetV2) plus four times the later-job mean per additional job (0.01 s for convolution graphs, 0.1 s for `linear-i16-per-row`, 8.5 s for ShuffleNetV2).
- **Container.** Sum of step limits plus 120 s (4,537 s for the current catalogue). On expiry the harness runs `docker kill` and removes the container.

The offline host unit test [checks/npu-conformance.py](../checks/npu-conformance.py) runs without Docker or the cache and verifies the 84-job plan, 55 input-line vectors, seeded-byte generation, line-coverage detection, the int32-bias rule (half-to-even rounding and clamping), failure verdicts, runner bindings and lane scheduling, timeouts, and pinned-file tamper refusal.

## Planned board capture contract and remaining work

A board capture session will write one directory containing `capture.json` and output files named `output<i>.bin` to match the simulator outputs. `capture.json` will record the image SHA-256, source hashes for the NPU runtime, service, and driver, and the cache maintenance form (whole buffer or written range), plus one row per job with model name, network binary graph (NBG) SHA-256, input SHA-256, output SHA-256 and byte length, job order, completion mode, interrupt count, and session fault state.

Board conformance will hold when every board output matches the stored simulator output in the board job order, every job completes via the interrupt path with one NPU interrupt, and no session retains a fault. Because `a733_npu_memory_publish` and `a733_npu_memory_finish` both invalidate the output buffer, a job pair detects the loss of both invalidations or a wrong memory attribute, while per-operation cache coverage comes from [checks/npu-memory.c](../checks/npu-memory.c).

Remaining gaps are tracked in the [conformance evidence record](evidence/npu-conformance.jsonl).

- **Board capture producer and reader.** No board application currently writes `capture.json` and output binaries in the board job order, and the capture comparator awaits that producer.
- **Operator reference gaps.** Adding a pinned-compiler catalogue graph containing `ConcatLayer` and `TensorCopy` with a reference would close the remaining simulator layer gap.
