# Recorded linear-layer grids reach 3.20 GMAC/s

The `gpu-linear-replay` benchmark submits all 148 matrix-multiplication job
grids captured from a reference Mimus speech recognition recording over the raw
GPU compute queue. Each paired program uses the original model weights alongside
deterministic synthetic signed 16-bit (`int16`) activation codes matching the
original symmetric range, executing 565,289,472 useful integer
multiply-accumulate (MAC) operations. Timing measures firmware KICK to hardware
interrupt completion per job, excluding audio feature production, CPU
inference, and readout
([gpu-linear-replay.jsonl](../evidence/gpu-linear-replay.jsonl)).

The baseline integer control comes from Mimus revision `8f80cd030`, whose
compiled 8,128-byte Unified Shading Cluster (USC) shader matches the shader
section of the historical production Executable and Linkable Format (ELF)
binary byte for byte. Host preparation verifies generated grid dimensions
against every recorded `GPUTIME` grid. Every board replay checks all 1,737,312
output sums and 230,848 lane completion tags per program against CPU
arithmetic. Both model weight leases are sealed read-only inputs, while
activation inputs and result outputs follow the standard queue cache
publication and acquisition rules
([apps/gpu-linear-replay/README.md](../../apps/gpu-linear-replay/README.md)).

## Shared operands and index reuse

The optimized kernel preserves the 16-row by 16-channel workgroup tile and
projection dimension of the control. Each lane loads four signed weight bytes
(`int8`) and four signed activation halfwords (`int16`). The 32 lanes in each
workgroup publish those packed operands into 96 on-chip common-store words and
reuse them across an eight-deep reduction tile, reducing global memory waits
from six Wait-for-Data-Fence (`WDF`) instructions to two per 64 MACs. Each lane
accumulates eight 32-bit partial sums for its eight assigned outputs.

Because a full-range `int16 × int8` product reaches `−32768 × −128 = +2²²`, an
inner 32-bit sum is capped at 504 products (the largest multiple of eight below
the signed 32-bit overflow point at 512 products). The shader reduces those
signed 32-bit partials into exact signed 64-bit outputs and switches to 64-bit
accumulation from depth 512 onward. Each tiled program also runs a boundary
verification job with 512 terms of `−32768 × −128` and confirms the exact
`+2³¹` result ([pvr-compute-linear-tiled.cl](../../checks/pvr-compute-linear-tiled.cl)).

| Program | Groups per 64 MACs | Temps per lane | Total kick-to-completion time | Useful GMAC/s |
| --- | ---: | ---: | ---: | ---: |
| Original sources and pinned PCO | 216 | 94 | 219.189 ms | 2.5790 |
| Cooperative tile and pinned PCO | 301 | 75 | 229.523 ms | 2.4629 |
| Cooperative tile with PCO width and load changes | 253 | 75 | 194.913 ms | 2.9002 |
| Same program with PCO predication enabled | 250 | 75 | 193.857 ms | 2.9160 |
| Same program with PCO common-store offset folding and index reuse | 231 | 75 | 180.822 ms | 3.1262 |

Staging operands in the common store eliminates repeated global DRAM reads,
while scalar indexed coefficient addressing adds instruction groups. PowerVR
Compiler (PCO) bitfield-extract simplification eliminates 48 groups per 64 MACs
between the first two tiled compiler variants. Because both variants still
execute two `WDF` waits per tile, overlapped data requests do not explain that
improvement. Predication removes three more groups per tile, and folding byte
offsets into constant coefficient offsets while reusing a single physical index
register (`IDX0` writes drop from 19 to 14 per inner loop) adds a further 7.2%
gain in measured board replay time
([gpu-linear-replay.jsonl](../evidence/gpu-linear-replay.jsonl)).

The 16.128 billion MACs per second (GMAC/s) hardware integer ceiling assumes
every pipeline issues one integer MAC every clock at 1008 MHz. The packed
indexed shader issues 231 groups per 64 MACs across 591,765,504 padded MACs,
setting an ideal issue floor of 132.43 ms (4.27 useful GMAC/s). Measured
execution leaves 48.39 ms above that floor for launch overhead, memory service,
and pipeline stalls. Its 75 temporary registers round up to 76 per lane, so the
1,792-word unified register store admits at most 11 resident 32-lane tasks
before common-store and slot caps. Those bounds rule out earlier 7.5–9.5 GMAC/s
estimates for this shader because reaching that rate requires both fewer
instruction groups and fewer stalls. Across the 148-job replay, the optimized
kernel gains 21.2% over the original shader and reaches 19.4% of the hardware
Phase-0 integer ceiling
([gpu-linear-replay.jsonl](../evidence/gpu-linear-replay.jsonl)).

| Rows × depth × channels × projections | Jobs | Original GMAC/s | Optimized GMAC/s |
| --- | ---: | ---: | ---: |
| 640 × 1584 × 64 × 1 | 2 | 3.2488 | 3.9927 |
| 520 × 1584 × 64 × 1 | 1 | 3.1691 | 3.9505 |
| 90 × 176 × 240 × 1 | 32 | 2.4960 | 2.9404 |
| 90 × 704 × 64 × 1 | 32 | 2.3280 | 2.9801 |
| 90 × 176 × 64 × 3 | 16 | 2.4437 | 2.8798 |
| 90 × 176 × 48 × 1 | 32 | 1.9635 | 2.1827 |
| 179 × 176 × 48 × 1 | 16 | 2.2261 | 2.4959 |
| 90 × 176 × 112 × 1 | 16 | 2.2455 | 2.7077 |
| 90 × 176 × 368 × 1 | 1 | 2.5104 | 3.1663 |

With the default System-Level Cache (SLC) policy, the packed cooperative shader
leads all nine shapes at 3.199 useful GMAC/s. The
[operand-layout analysis](gpu-operand-layout.md) compares expanded-operand
variants, coefficient-store access counts, and the resulting CPU-versus-GPU
placement bound.
