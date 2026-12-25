# Exact mimus integer matrix products on the GPU

A Mimus linear layer multiplies signed 16-bit (`int16`) activation codes by
signed 8-bit (`int8`) weight codes, sums the products exactly, and then
converts each sum to 32-bit float (`float32`) once and applies scaling, bias,
and optional residual addition in a fixed order called the read-out. This
component computes the exact integer sums on the PowerVR GPU while the CPU runs
the read-out so the final floating-point output stays bit-identical to Mimus's
CPU path. The [design](designs/gpu-mimus-compute.md) states the original
performance budgets, and [gpu-mimus-compute.jsonl](evidence/gpu-mimus-compute.jsonl)
compares host measurements against them. Linear-layer placement between CPU and
GPU is governed by [recognition-dispatch.md](recognition-dispatch.md).

This component is implemented, and two standalone exact-sum shapes (`K=512` and
`K=516`) passed on the physical GPU on port 3-1 under the conditions listed
below. Current recognition uses the generic OS compute queue described in
[gpu-mimus-service.md](gpu-mimus-service.md). The external Mimus checkout
pinned by [apps/mimus/source.json](../apps/mimus/source.json) owns the shader
source, linked Unified Shading Cluster (USC) bytes, job adapter, and engine
hook. Paths starting with `sunstoneos/` below belong to that Mimus checkout.
On port 3-1, the pinned eight-worker Mimus build also completed a 512-frame
checked recognition run with 336 GPU jobs ([status/gpu.md](status/gpu.md),
[status/mimus.md](status/mimus.md)), while CPU-only placement remains faster
and selected for production recognition. The standalone exact-sum program
exceeds two original design budgets at 3.39 GPU instruction groups per
multiply-accumulate (MAC) against 1.75 and 7,624 code bytes against 4,000.

## Parts

| Part | Source | Role |
| --- | --- | --- |
| Kernel | [pvr_mimus_linear.cl](https://github.com/pedapudi/mimus/blob/port/sunstoneos-split/sunstoneos/shaders/pvr_mimus_linear.cl) | Computes exact sums, lane tags, and completion ordering for one job |
| Linked program | `sunstoneos/apps/mimus/gpu_linear_program.c` in Mimus | Application-owned compiled USC shader bytes and descriptor |
| Job adapter | `sunstoneos/apps/mimus/gpu_linear.c`, `gpu_linear_job.h` in Mimus | Tensor admission, job sizing, argument packing, cache extents, and tag checks |
| Read-out entry | [pvr_compute_mimus_readout.h](https://github.com/pedapudi/mimus/blob/port/sunstoneos-split/sunstoneos/include/pvr_compute_mimus_readout.h) | Portable C read-out of `int32` and `int64` sums for plain and residual layers |
| Shared encoders | [pvr_compute_job.c](../drivers/gpu/pvr_compute_job.c) | Profile-3 Programmable Data Sequencer (PDS) data and code, fence program, Compute Data Master (CDM) stream, and firmware command |
| Compiler command | [gpu-program-compile.py](../tools/gpu-program-compile.py) `--session` | Compiles profile-3 kernels without a sealed package |

## Exact sums from 32-bit arithmetic

Activation codes satisfy $|x| \le 32{,}767$ and weight codes satisfy
$|w| \le 128$, so any sum of at most 512 products stays below $2^{31}$ in
magnitude regardless of accumulation order. The kernel sums reduction length
$K$ in chunks of at most 512 products into a signed 32-bit integer `c`. Across
chunks, it maintains two 32-bit accumulators per output. `lo` holds the sum
modulo $2^{32}$, and `t` holds the sum of arithmetic shifts `c >> 8`. Letting
$E$ denote the sum of the discarded low bytes `c & 255`, the exact sum equals
$256 t + E$ with $0 \le E < 256 \times \text{chunks}$. The upper 32-bit word is
therefore

```c
hi = (t >> 24) + ((uint32)(t << 8) > lo);
```

Because `(uint32)(t << 8)` equals $(\text{sum} - E) \bmod 2^{32}$, it exceeds
`lo` if and only if adding $E$ wrapped past $2^{32}$. This formula stays exact
for all $K < 2^{16}$, keeping $|t| < 2^{30}$ and $E < 2^{16}$, and uses three
instructions per chunk and output compared with five for a carry-chain rule. A
job writes one `int32` per output when $K \le 512$ (Mimus's `fits32` case) and
one `int64` otherwise.

## Kernel

Each GPU lane computes a 4-row by 4-channel tile, so a 32-lane workgroup of
local shape `(4, 8)` covers 16 channels by 32 rows. Every four steps along $K$,
each lane loads 12 aligned 32-bit words (four weight words and two activation
words per row), extracts 32 signed bytes and halfwords, and performs 64
multiply-adds. Load indices clamp to the job's last row and channel so padded
lanes read admitted memory only.

The 32-byte argument record uses eight little-endian 32-bit words.

| Words | Content |
| --- | --- |
| 0–1 | GPU address of channel 0's weight codes |
| 2–3 | GPU address of row 0's activation codes |
| 4 | `K` in the low 16 bits and `n_gpu` in the high 16 bits |
| 5 | `rows` |
| 6 | Weight stride in the low 16 bits and activation stride in the high 16 bits (bytes) |
| 7 | `sequence` |

Because the shader reads no workgroup counts, the compiler allocates three
coefficients for workgroup IDs. The PDS initializer still writes all seven
slots with zero counts while each job's CDM stream carries its actual grid
dimensions.

**Completion proof.** Every lane, including padded lanes, writes the job's
32-bit sequence number into its dedicated tag word after all sum stores finish.
The output region reserves the first 64 KiB for tag words followed immediately
by the sums, placing each job's tags at the top of the tag area right below its
sums. Because the pinned Mesa compiler removes `mem_fence` inside a 32-lane
workgroup, the kernel sets the issue-data-fence flag on every sum store. The
compiler expands each flagged store into `st`, `idf`, and `wdf` (store, issue
data fence on that address, wait for data fence), and the tag store executes
after the final wait. `checks/gpu-mimus-program.py` verifies this ordering in
the compiler listing.

**Branchless out-of-bounds stores.** Any store to a channel beyond `n_gpu` or
to the high word of an `int32` sum targets the lane's own tag word, which the
final tag store overwrites. Because the store loop over a lane's rows has a
runtime trip count, the compiler keeps a single copy of the store block.

## GPU address layout

| Range | GPU address | Size | GPU access |
| --- | --- | --- | --- |
| Model regions | `0x43000000`, `0x43800000` | 8 MiB each | Read-only |
| Arena span (Mimus's activation arena) | `0x46000000` | 12 MiB | Read-only |
| Output region (64 KiB tags, then sums) | `0x46C00000` | 2 MiB | Read-write |
| Job page (context PDS heap) | Runtime-chosen | 4 KiB | Read-only |
| Program pages (context USC heap) | Runtime-chosen | 8 KiB | Read-only |

The generic compute queue owns the job page and command encoding. As defined in
[pvr_compute_queue.h](../include/pvr_compute_queue.h), each job slot places PDS
data at byte 0, the PDS dispatch program at byte 128, the fence PDS program at
byte 192, the CDM stream at byte 256, and application arguments at byte 320.

## Application job adapter

Mimus opens one generic queue context with four memory leases (output, two
model regions, and the activation arena). `mimus_gpu_job_rows` bounds each job
by arithmetic work, output buffer capacity, and available tag words.
`mimus_gpu_linear_job` builds the argument words, lease-relative bindings, and
cache maintenance extents. `mimus_gpu_tags_complete` verifies that every lane
wrote the expected sequence number after completion.

The OS compute queue validates lease extents, runs CPU cache maintenance, and
serializes firmware commands. Mimus's engine hook consumes the returned sums
before reusing the output region for another job. Numerical admission and
floating-point read-out stay in the application, while
[gpu_queue.h](../include/gpu_queue.h) defines the OS service boundary.

## Read-out

`pvr_mimus_readout_i32`, `pvr_mimus_readout_i64`,
`pvr_mimus_readout_i32_accumulate`, and `pvr_mimus_readout_i64_accumulate`
evaluate `value = (0 + (float(sum) × ws[n]) × xs[r]) + (bias[n] or 0)` and, for
residual layers, `y = y + alpha × value`, matching Mimus's exact order in
`gemm_combine_portable.cc` and `kernels.cc`. They must compile with
`-ffp-contract=off` to prevent fused multiply-add rounding changes. Because
every `int64` sum has magnitude below $2^{53}$, converting through `double`
is exact and the single rounding to `float` matches `static_cast<float>(sum)`,
allowing the compiler to vectorize with AArch64 `SCVTF` on 2D lanes followed by
`FCVTN`.

## Checks

These host checks verify compilation, grid arithmetic, cache ordering, and
read-out without executing USC instructions on hardware. They use the Mesa
build described in [gpu-compute-programs.md](gpu-compute-programs.md) and the
Mimus checkout pinned in `apps/mimus/source.json`.

```sh
export LD_LIBRARY_PATH=~/.cache/sunstoneos/gpu-producer-host/usr/lib:~/.cache/sunstoneos/gpu-producer-host/usr/lib/x86_64-linux-gnu
PY="env PYTHONDONTWRITEBYTECODE=1 $HOME/.cache/sunstoneos/venv/bin/python"
$PY checks/gpu-mimus-program.py --mesa-source ~/.cache/sunstoneos/gpu-producer-build/mesa \
  --mesa-build ~/.cache/sunstoneos/gpu-producer-build/build \
  --ninja ~/.cache/sunstoneos/gpu-producer-venv/bin/ninja --output OUT/program
$PY checks/gpu-mimus-layers.py --mimus ~/git/mimus-worktrees/sunstoneos --output OUT/layers
$PY checks/gpu-mimus-readout.py --output OUT/readout
$PY checks/gpu-mimus-time-model.py --calls OUT/layers/calls.txt \
  --program OUT/program/program-check.json --readout OUT/readout/readout-check.json
```

- **`gpu-mimus-program.py`** compiles the kernel with the pinned compiler,
  checks that the linked constant matches its code, byte length, register
  count, and digests, counts inner-loop instruction groups per MAC, verifies
  the store-fence-tag sequence in the compiler listing, cross-compiles the
  session code for AArch64 with `-Werror`, and counts admission compares.
- **`gpu-mimus-layers.py`** compiles the kernel source as C over its workgroup
  grid alongside the session code, linked program, read-out entry, and
  `gemm_combine_portable.cc`. A write-back cache model requires `DC CVAC`
  before GPU reads and `DC CIVAC` before CPU reads, while mapping the output
  region `PROT_READ` outside the modeled GPU so stray CPU writes fault. It runs
  all 204 calls from the benchmark recording and compares every output byte
  with Mimus's CPU path, plus refusal, stray-store, partial-call failure,
  stale-tag, omitted-maintenance, chunk-limit (`K = 1,584` and `K = 3,520`),
  and `RESET`/`LOST` cases under AddressSanitizer and
  UndefinedBehaviorSanitizer.
- **`gpu-mimus-readout.py`** compiles the read-out entry for AArch64 with
  Mimus's compute flags, executes it under Unicorn on edge inputs (`-0`,
  `±(2^24+1)`, `int32` limits, `±2^34`, and sums reconstructed from 32-bit
  chunks), verifies bit-exact matches against scalar `float32` evaluation, and
  counts instructions per output.
- **`gpu-mimus-time-model.py`** replays the call list across core 6, core 7,
  and the GPU. Passing `--program` and `--readout` substitutes measured group,
  register, and instruction counts to estimate issue-bound GPU time and
  latency-bound times across `--load-cycles` (default 50, 100, 200, and 400
  GPU clocks).

## What other owners provide

- **OS GPU runtime ([gpu-mimus-service.md](gpu-mimus-service.md)).** Provides
  the generic compute queue, 256 KiB-capped GPU virtual memory mappings,
  firmware compute context, command rings, completion interrupts on SPI 63
  (INTID 95), cache maintenance, and lifecycle recovery. The OS image zeroes
  and cleans output memory before applying its CPU read-only mapping.
- **Mimus engine ([gpu-recognition.md](designs/gpu-recognition.md)).**
  Implements the exact-sum hook in `sunstoneos/apps/os/gpu_hook.cc`, splitting
  linear calls on 32-row boundaries, checking lane completion tags, computing
  CPU channels, running `Combine()`, and falling back to the CPU for any rows
  the GPU did not return.

The historical returning [exact-sum caller](designs/gpu-exact-sum-caller.md)
verified two standalone bounded shapes on hardware as described below.

## Two exact-sum shapes pass on the board

On 2026-10-28, the returning exact-sum caller executed `K=512` and `K=516`
(each with 33 rows and 17 channels) at 1008 MHz and 960 mV on port 3-1. All
1,122 output sums matched scalar CPU arithmetic with zero bad tags or guard
corruptions. Context cleanup, firmware idle and `OFF` acknowledgements,
hardware isolation, and provider parking all completed, and the board returned
automatically to Boot ROM over USB without manual reconnection.

The frozen binary SHA-256 is
`305ab703202b95337b06ccaa4de1b3ae9c7fa9f4eb63fee7bde2a30f877e8144`. Local
capture and terminal records live under
`~/.cache/sunstoneos/evidence/sol-resume-20261028/port-3-1/gpu-exact-sum/`.
Those two shapes established exact-sum execution in that standalone caller,
while full recognition, production read-only output mapping, and physical fault
recovery were tracked separately.

A companion CPU-only cache-permission probe also passed on 2026-10-28, running
the unchanged EL1 cache-maintenance helper across a read-only 4 MiB mapping at
a relocated address and returning normally to Boot ROM.

## Remaining board evidence

- Confirm zero tag mismatches and bit-exact outputs when running unchecked
  production recognition while multiple CPU cores rewrite activations in the
  shared arena without per-sum CPU recomputation.
- Verify on hardware that a job with a deliberately omitted workgroup lane is
  caught by the missing-tag check.
- Measure per-layer GPU time against a single-load latency probe to isolate
  instruction issue rate, load latency, task residency, and whether per-store
  data fences or per-load waits dominate the loop.
- Verify boot tag clearing and EL1 cache maintenance directly at the production
  output address alongside fault recovery during inference.
