# Exact and rounded mimus linear layers on the NPU compiler and simulator

This document records a **host and simulator research study** using the pinned NPU compiler, the Vivante SDK simulator, native host checks, and Unicorn instruction emulation. No physical board or NPU ran these experiments, and the cost analysis evaluates the retired synchronous session runtime instead of the current shared-slot runtime.

In the SDK simulator, the A733 neural processing unit (NPU) reproduces exact integer sums for a mimus int8-weight linear layer when the CPU splits each 16-bit signed (INT16) activation into four base-16 digits. Every simulated partial sum is exact, and the CPU float32 read-out matches the portable mimus kernel bit for bit. None of the eight three-bit output type codes in the network binary graph (NBG) descriptor returns 32-bit sums in the simulator. On the retired synchronous runtime, one exact digit layer costs about 13.4 times the CPU cycles of the Cortex-A76 NEON kernel it would replace, so it is not used. A single-rounding INT16 layer meets the float32 word error rate (WER) pass criterion on three held-out speech sets in simulation.

## How mimus computes linear layers

The P4 build of the mimus speech recognizer stores linear-layer weights as signed 8-bit (`int8`) codes with one 16-bit floating-point (`fp16`) scale `ws[n]` per output row `n`. In INT16 activation mode, mimus quantizes each input row `x` with a per-row float32 scale `s = max|x| / 32767`, multiplies by `1 / s` in float32, and rounds half to even, clamping to `[-32767, 32767]` (mimus `train/quant.py`). The portable kernel `MimusGemmS16FC` forms the exact integer dot product `S[n]` over the quantized codes and computes `(float(S[n]) * ws[n]) * s + bias[n]` in float32.

Because `|S[n]| <= 32,767 * 127 * K`, a signed 32-bit accumulator holds the exact sum for reduction length `K <= 516`. A compiled NPU graph stores one static input scale, whereas mimus scales each input row independently. Running an NPU layer at unit scale on raw integer codes leaves per-row scaling to the CPU read-out.

## Three compiled layer variants

The study scripts live in the external `pedapudi/mimus` repository (`port/sunstoneos-split` branch under `sunstoneos/`). [npu-mimus-linear.py](https://github.com/pedapudi/mimus/blob/port/sunstoneos-split/sunstoneos/tools/npu-mimus-linear.py) parses a mimus model file (checking every tensor CRC), generates eight seeded test rows, quantizes them with the mimus rule, and computes the reference output. [npu-mimus-linear.sh](https://github.com/pedapudi/mimus/blob/port/sunstoneos-split/sunstoneos/tools/npu-mimus-linear.sh) imports the generated ONNX graph inside the pinned compiler container, substitutes mimus scales into the quantize file, exports the NBG, and runs the SDK simulator on the exact codes. Three forms were built.

- **INT16 layer.** An ONNX MatMul and Add whose float weights equal `int8` codes times `ws[n]`. Inputs use INT16 at one shared activation scale across the eight rows, weights use per-channel `int8` with `ws[n]`, biases use signed 32-bit (`int32`) codes in units of activation scale times `ws[n]`, and outputs use INT16 scaled to the output range.
- **Base-16 digit layer (`--digits`).** Each INT16 code `x` is split as `x = d0 + 16*d1 + 256*d2 + 4096*d3`, with `d0`, `d1`, and `d2` in `[-8, 7]` and `d3` in `[-8, 8]`. The reduction length `K` is partitioned into `C = ceil(K / 32)` chunks of length `L` differing by at most one. Chunk `c` takes one INT8 input of shape `[4R, L]` for `R` rows (row `4r + j` holds digit `j` of row `r`), applies the `int8` weight codes at unit scale with zero bias, and outputs an INT16 partial sum tensor of shape `[4R, N]` at unit scale. Each partial `P[j, c, n] = sum(d_j[k] * w[k, n])` stays within `[-L * 8 * max|w|, L * 8 * max|w|]`. The script refuses weight code `-128`, any bound above `32,767`, or more than eight chunks (the historical 8-tensor cap of the native assembler at study time). Input rows use independent maxima.
- **Unit-scale INT16 layer (`--unit`).** The INT16 layer with unit scales and zero bias, clamping sums to INT16. It serves as the base binary for the descriptor output-type probe.

[npu-mimus-kernel.cc](https://github.com/pedapudi/mimus/blob/port/sunstoneos-split/sunstoneos/checks/npu-mimus-kernel.cc) compiles the unmodified portable mimus kernel on the host and confirms bit-identical float32 outputs against the study reference. For digit studies, it calls [npu-mimus-digits.cc](https://github.com/pedapudi/mimus/blob/port/sunstoneos-split/sunstoneos/checks/npu-mimus-digits.cc) to verify simulator inputs, recombine simulated partials, and compare every read-out float with `MimusGemmS16FC`.

## INT16 layer accuracy in the simulator

Three encoder-block-0 layers from the P4 base model (SHA-256 `f73ccd024645387d2679eea97ae11d0c33f5e4be81b39a9430d1f5d285e8089d`, seed `20261021`, shared row maximum `4.0`) were compiled and simulated.

| Layer | K × N | Largest &#124;sum&#124; | Codes equal to one rounding of exact result | Equal with int32 bias | Read-out floats differing from `MimusGemmS16FC` | Largest error / output step |
| --- | --- | ---: | ---: | ---: | ---: | --- |
| Attention query projection | 176 × 176 | 22,917,137 | 1,408 of 1,408 | 1,408 of 1,408 | 1,407 of 1,408 | 0.000233 / 0.000467 |
| First feed-forward, first linear | 176 × 704 | 25,538,357 | 5,630 of 5,632 | 5,632 of 5,632 | 5,632 of 5,632 | 0.00211 / 0.00421 |
| First feed-forward, second linear | 704 × 176 | 30,775,865 | 1,406 of 1,408 | 1,408 of 1,408 | 1,406 of 1,408 | 0.00276 / 0.00552 |

When bias is quantized to an `int32` code in accumulator units (`s * ws[n]`), every simulator output code equals one rounding of the exact accumulator, confirming no precision loss inside the accumulation itself. The compiler emits a neural-transpose step, one fully connected neural operation, and a second transpose step, keeping intermediates in internal SRAM. Recompiling the query projection reproduces the catalogued NBG `4872524cf2bd0681e9b17c8a8bcaa61615dc925e31313d6d1f0dba2fea4eacb0` (`linear-i16-per-row` in [npu-fixtures.json](../tools/npu-fixtures.json)) byte for byte.

## Output-type descriptor probe for 32-bit sums

The compiler rejects INT32 output tensors during NBG export ("Fatal model generation error: 64768", exit status 253 after SDK graph verification returns `-3`). To test whether the hardware descriptor encodes INT32 directly, [npu-mimus-probe.py](https://github.com/pedapudi/mimus/blob/port/sunstoneos-split/sunstoneos/tools/npu-mimus-probe.py) diffed compiled query projections varying only output type (INT16, INT8, UINT8) or output scale.

- **Output data type.** Encoded across three bits (word 1 bits 4 to 5 and word 15 bit 21) of the 192-byte fully connected descriptor. INT16 uses code 4, while INT8 and UINT8 share code 0 (INT8 adds output zero point 128 in word 22 bits 8 to 15).
- **Output strides and buffer size.** Word 8 high half, word 17 low half, and word 18 low 26 bits (in 64-byte units) each halve for 8-bit outputs.
- **Post-shift.** Word 2 bits 27 to 31 decrement by one when the output step doubles, accompanied by updated per-channel multipliers in the coefficient stream.
- **Following transpose.** Word 5 equals 2 for 16-bit elements and 1 for 8-bit elements, while words 8, 10, 16, 17, and 20 hold strides and buffer size.

Although the simulator's assertion strings list twelve NN data types including INT32, patching all eight three-bit codes into the unit-scale query projection (and repairing section and primary CRCs so `nbg_checksum_verify` accepts all 29 copies) yielded no 32-bit sums. Rewriting code 4 unchanged reproduced the compiled output.

- **Type field only.** Codes 0, 1, 2, 5, 6, and 7 ran and matched none of the 1,408 sums. Code 3 aborted the simulator with `"Don't support U16 in NN"`, identifying code 3 as UINT16.
- **Type with 32-bit layout.** Codes 1 through 7 with doubled output strides and buffer size, transpose element word 2, 3, or 4 with doubled strides and buffer, and doubled INT16 output count still returned no INT32 sums (code 3 again triggered the U16 assertion).

The [fourth output type bit](vendor-firmware/data/npu-image-schedule.json)
is word 20 bit 26. For signed 8-bit convolutions, type 9 with per-channel
scaling disabled preserved the biased INT32 sums in the pinned simulator.
On the board, this mode clipped sums to 16 bits and left part of the
output unwritten. The loader rejects it. The [integer shader](npu-conformance.md#integer-convolution)
keeps the sum in registers through both rounding steps. The patched
projection probes above were simulator-only artifacts.

## Base-16 digit partial sums are exact

Every base-16 digit graph compiled and returned exact partial sums and bit-identical float32 read-outs.

| Study | Chunks | Partials equal | Partial range | Recombined sums equal | Read-out floats differing from `MimusGemmS16FC` |
| --- | --- | ---: | ---: | ---: | ---: |
| Query projection, 176 × 176 | 6 (30, 30, 29, 29, 29, 29) | 33,792 of 33,792 | −5,006 to 4,283 | 1,408 of 1,408 | 0 of 1,408 |
| Range fixture, 176 × 176 | 6 | 33,792 of 33,792 | −30,480 to 30,480 | 1,408 of 1,408 | 0 of 1,408 |
| First feed-forward, first linear, 176 × 704 | 6 | 135,168 of 135,168 | −4,889 to 5,064 | 5,632 of 5,632 | 0 of 5,632 |

The range fixture keeps the query projection's scales and bias while setting weight columns to `+127`, `-127`, alternating `+/-127`, and random values, and input rows to `+32,767`, `-32,767`, `30,584` (digits `-8, -8, -8, 8`), `-2,184` (digits `-8, -8, -8, 0`), alternating `+/-32,767`, and random values, hitting the worst-case bound `30 * 8 * 127 = 30,480` in both signs. The second feed-forward linear (`K = 704`) needs 22 chunks and was refused by the script's historical 8-chunk cap.

In [npu-mimus-digits.cc](https://github.com/pedapudi/mimus/blob/port/sunstoneos-split/sunstoneos/checks/npu-mimus-digits.cc), recombination uses `int32` lanes (`|S| <= 8 * 32,768 * 4,369 < 2^31` for up to eight chunks). Compiled with the AArch64 NEON backend flags and traced under Unicorn, splitting 8 rows of the query projection takes 12,230 instructions and recombination plus float32 read-out takes 41,341 instructions.

## Cost comparison against the Cortex-A76 NEON kernel

[npu-mimus-cost.c](https://github.com/pedapudi/mimus/blob/port/sunstoneos-split/sunstoneos/checks/npu-mimus-cost.c) assembled both query-projection graphs and derived per-job CPU event counts for 8 rows (one streaming chunk of eight encoder frames) under the **retired synchronous session runtime** (SUBMIT copy, per-job SHA-256 and command-END scans, page-table checks, whole-buffer cache maintenance, output copy, and three queue round trips for SUBMIT, WAIT, and REAP).

| Event per job (8 rows) | INT16 layer | Digit layer |
| --- | ---: | ---: |
| NN multiply-accumulates | 247,808 | 991,232 |
| Bytes copied in by SUBMIT | 2,816 | 5,632 |
| Bytes copied out | 2,816 | 67,584 |
| Bytes cleaned / cleaned and invalidated / invalidated | 4,096 / 4,096 / 4,096 | 24,576 / 73,728 / 73,728 |
| Bytes hashed with SHA-256 | 37,064 | 54,120 |
| Command words checked for END | 65,511 | 65,427 |
| Page translations | 556 | 642 |
| Page-table words read | 5,120 | 5,120 |
| Queue round trips | 3 | 3 |
| CPU DDR bytes read / written | 587,264 / 5,632 | 671,232 / 73,216 |
| Client instructions for digit split / recombination | none | 12,230 / 41,341 |
| NPU cycles, compiler estimate (`NN_EXT_SHOW_PERF=1`) | 11,193 | 51,104 |

[npu-mimus-cost.py](https://github.com/pedapudi/mimus/blob/port/sunstoneos-split/sunstoneos/tools/npu-mimus-cost.py) applied conservative cycle charges (1 cycle per client instruction, 25 cycles per hashed byte, 4 and 12 instructions per checked command and page-table word, 100 cycles per translation, 20 cycles per cache line, 0.5 cycles per CPU DDR byte, and 2,000 cycles per queue message). The packed AArch64 NEON `MimusGemmS16FC` kernel executes 332,354 instructions under Unicorn, modeled as 166,177 cycles across two NEON pipes (83.0 µs at 2,002 MHz on CPU-B, the maximum operating point in [cpu-clock.md](cpu-clock.md)). For comparison, one Cortex-A55 core measured 0.28 billion multiply-accumulates per second at 494 MHz (about 440,000 cycles for 8 rows). The A76 core itself has not been measured. With the service worker on CPU-L at 494 MHz and the NPU at 492 MHz, the digit layer's 51,104 estimated NPU cycles take 103.9 µs.

| Path, 8 rows | CPU cycles (client + service worker) | Client time from SUBMIT to output, CPU-B at 2,002 MHz | Against A76 kernel (cycles and time) |
| --- | ---: | ---: | --- |
| Digit layer, retired runtime | 2,231,903 | 4,419 µs | 13.4× and 53× |
| INT16 layer, retired runtime | 1,619,380 | 3,281 µs | 9.7× and 40× |
| Digit layer with four runtime optimizations | 105,571 | 230 µs | 0.64× and 2.8× |

On the retired runtime, per-job SHA-256 (1.35 million cycles) and scanning the 512 KiB command buffer (523,416 bytes) dominated cost. Per-row client work (split, recombination, copies, and tensor cache maintenance) was estimated at 21,348 cycles versus 20,772 for the kernel at one instruction per cycle, or 18,000 cycles at two instructions per cycle (breaking even only at about 744 rows per job, 93 times the 8-row streaming chunk).

The third row models four optimizations, later tracked in [npu-job-overhead.md](designs/npu-job-overhead.md) and the current runtime design.

- **In-place tensor access.** Revocable buffer pointers while the model is idle, eliminating both tensor copies.
- **Range-bounded cache maintenance.** Maintaining only active tensor bytes instead of full 4 KiB pages.
- **Read-only constant mappings.** Mapping descriptor, coefficient, and command pages read-only in NPU page tables so per-job hashing and command scans are unnecessary.
- **Combined completion and reap.** Returning buffer ownership in the completion reply.

Even with all four optimizations, the digit layer reduces CPU cycles to 0.64× the A76 kernel but still has higher wall latency whenever CPU-B runs above roughly 540 MHz (with CPU-L at 494 MHz) or 830 MHz (with CPU-L at 1,794 MHz). Above 1,600 MHz on CPU-B, the NPU's 103.9 µs alone exceeds the A76 kernel's 83.0 µs.

| CPU-B clock | A76 kernel | Digit layer with four optimizations | Ratio |
| ---: | ---: | ---: | ---: |
| 494 MHz | 336 µs | 318 µs | 0.94 |
| 1,014 MHz | 164 µs | 258 µs | 1.57 |
| 1,404 MHz | 118 µs | 242 µs | 2.04 |
| 2,002 MHz | 83 µs | 230 µs | 2.77 |

## Recognition accuracy of the INT16 variant

[npu-mimus-accuracy.py](https://github.com/pedapudi/mimus/blob/port/sunstoneos-split/sunstoneos/tools/npu-mimus-accuracy.py) evaluated the single-rounding INT16 rule across all 179 int8-weight, 16-bit-activation sites of the P4 simulation model (`int8_a16_punct/sim.pt`, SHA-256 `6c46d6f23f656e2fac0262c6baeaa84831d948e5af2f3f5b098c70269547a091`) using calibrated training statistics (SHA-256 `7e3c701c3dd7025cde3fe78ce21292f099c0cac63a1ec88269ac934d7f682fa6`). Each site used one static input scale at the 99.999th percentile of `|x|` clamped to `+/-32,767`, exact integer accumulation over int8 weights, an `int32` bias code, and one rounding to the calibrated output INT16 range `max|y| / 32,767`.

Using 10,000 paired utterance bootstrap resamples against float32 and the deployed per-row arithmetic, a set passes when the 95% confidence interval for relative WER change against float32 contains 0 and the point estimate is at most `+1%` (mimus `docs/int8_activations.md`). Development sets serve as held-out evaluation sets because `test-clean` and `test-other` are reserved.

| Set | Utterances | WER, INT16 variant | Float32 | Change against float32, 95% interval | Deployed arithmetic | Change against deployed |
| --- | ---: | ---: | ---: | --- | ---: | --- |
| dev-other | 2,864 | 8.067% | 8.073% | −0.07% [−0.64, +0.50] | 8.042% | +0.32% [−0.05, +0.69] |
| dev-clean | 2,703 | 3.630% | 3.619% | +0.30% [−0.54, +1.12] | 3.638% | −0.20% [−0.85, +0.42] |
| Device replay of dev-other | 600 | 10.456% | 10.466% | −0.09% [−1.27, +1.09] | 10.513% | −0.53% [−1.56, +0.55] |

All three sets pass in simulation. This simulation uses weights from `sim.pt` (a separate training build from `base.mimus`), does not model per-row dynamic input scaling transfer, and does not prove board recognition behavior.

## Implications and reproduction

- **Base-16 exact sums.** Multiply-accumulate count increases 4× and output volume increases 24× (24 partials per output channel) compared with the INT16 layer. Beating the A76 kernel on wall latency requires either a higher NPU clock, fewer NPU cycles per job, or a lower CPU-B clock.
- **Single-rounding INT16 variant.** Preserves WER within target bounds in simulation while altering individual activations from the deployed CPU kernel. The compiled query projection (`linear-i16-per-row`) is in [npu-fixtures.json](../tools/npu-fixtures.json) and verified in [npu-conformance.md](npu-conformance.md).

The reproduction scripts moved to the `pedapudi/mimus` repository (`port/sunstoneos-split` branch under `MIMUS/sunstoneos/`). Inside the pinned compiler container with `MIMUS/sunstoneos` mounted at `/mimus-npu`, the benchmark model at `/mimus-bench`, and a writable `/work` directory, run the following commands.

```sh
L=encoder.layers.0.self_attn.linear_q
bash /mimus-npu/tools/npu-mimus-linear.sh /mimus-bench/base.mimus /work/q-int16 $L
bash /mimus-npu/tools/npu-mimus-linear.sh /mimus-bench/base.mimus /work/q-digits $L --digits
bash /mimus-npu/tools/npu-mimus-linear.sh /mimus-bench/base.mimus /work/q-range $L --digits --range
bash /mimus-npu/tools/npu-mimus-linear.sh /mimus-bench/base.mimus /work/q-unit $L --unit
python3 /mimus-npu/tools/npu-mimus-probe.py patch /work/q-unit/export_nbg_unify/network_binary.nb \
  /work/patched.nb --code 5 --wide 4
```

On the host against a mimus checkout at `MIMUS` (using `MIMUS/sunstoneos/checks/` for the study check sources and SunstoneOS `drivers/npu/` for the NBG library), build and run the host verification binaries.

```sh
clang++-21 -std=c++20 -O1 -ffp-contract=off -I MIMUS/firmware/components/asr/include \
  MIMUS/sunstoneos/checks/npu-mimus-kernel.cc MIMUS/sunstoneos/checks/npu-mimus-digits.cc \
  MIMUS/firmware/components/asr/src/gemm_combine_portable.cc -o kernel
./kernel STUDY_DIRECTORY
clang-21 -std=c11 -O1 -Iinclude MIMUS/sunstoneos/checks/npu-mimus-cost.c \
  drivers/npu/nbg_model.c drivers/npu/nbg_assembly.c drivers/npu/nbg_relocation.c \
  drivers/npu/nbg_checksum.c -o cost
./cost INT16.nb DIGIT.nb > events.jsonl
```

For Unicorn instruction counts, compile `MIMUS/sunstoneos/checks/npu-mimus-digits.cc` and the `port/sunstoneos` branch's `gemm_combine_portable.cc` with `-march=armv8.2-a+nolse -mtune=cortex-a55 -mno-strict-align -fbuiltin -DMIMUS_AARCH64_NEON=1`, link `counts.elf` with `ld.lld`, and run the cost script.

```sh
python MIMUS/sunstoneos/tools/npu-mimus-cost.py --elf counts.elf --study q-digits \
  --events events.jsonl --int16-log q-int16/export.log --digit-log q-digits/export.log \
  --report cost.json --cpu-b-mhz 2002 --cpu-l-mhz 494
```

The study used mimus revision `46d8e64aa5eb841f19c4205113b030e501b72c7a` for the portable kernel and `3e05158e31cb3de952f77526794f6772281e3668` on `port/sunstoneos` for the AArch64 NEON kernel. Raw study outputs and simulator logs remain under `~/.cache/sunstoneos/evidence/npu-exact-sum-20261022/`.
