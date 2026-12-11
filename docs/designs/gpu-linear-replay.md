# Recorded linear-layer grids reach 3.20 GMAC/s

The `gpu-linear-replay` application submits the 148 job grids from the
reference Mimus recognition recording over the raw GPU queue. The paired
programs use the original model weights and deterministic synthetic
activation codes with the original symmetric range. The reference work is
565,289,472 useful integer MACs. The result measures kick to hardware
completion for each job. The recognition pipeline's production of codes,
CPU inference and readout run outside this replay. [Board evidence](../evidence/gpu-linear-replay.jsonl)

The original integer control comes from Mimus revision `8f80cd030`.
The compiled 8,128-byte shader is identical to the shader section of the
historical production ELF. Host preparation checks the generated grid counts
against each recorded `GPUTIME` grid. Every replay checks 1,737,312 integer
sums and 230,848 lane completion tags per program using CPU arithmetic.
Both model leases are sealed, read-only inputs. The activation and output
use the existing cache publication and acquisition rules. [Replay recipe](../../apps/gpu-linear-replay/README.md)

## Shared operands and index reuse

The optimized program keeps the same 16-row, 16-channel workgroups and
projection dimension. Every lane loads four signed weight bytes and four
signed activation halfwords. The workgroup's 32 lanes publish these operands
in 96 common-store words and reuse them to compute an eight-deep tile. The two
global waits replace the control's six waits per 64 MACs. Each lane assigns
one 32-bit sum to each of its eight outputs.

Full-range int16 × int8 products can be as large as 2²². The shader therefore
limits an inner sum to 504 products, the largest safe multiple of eight.
It reduces the signed partial sums to exact 64-bit output and uses that
format from depth 512, where the positive sum first reaches 2³¹. Each tiled
program also runs a separate job with 512 terms of −32768 × −128 and verifies
the result as +2³¹. [Shader source](../../checks/pvr-compute-linear-tiled.cl)

| Program | Groups per 64 MACs | Temps per lane | Total kick-to-completion time | Useful GMAC/s |
| --- | ---: | ---: | ---: | ---: |
| Original sources and pinned PCO | 216 | 94 | 219.189 ms | 2.5790 |
| Cooperative tile and pinned PCO | 301 | 75 | 229.523 ms | 2.4629 |
| Cooperative tile with PCO width and load changes | 253 | 75 | 194.913 ms | 2.9002 |
| Same program with PCO predication enabled | 250 | 75 | 193.857 ms | 2.9160 |
| Same program with PCO common-store offset folding and index reuse | 231 | 75 | 180.822 ms | 3.1262 |

The common store reduces repeated global loads, while scalar coefficient
addressing consumes more instruction groups. PCO's extract simplification
accounts for 48 fewer groups per 64 MACs between the tiled compiler
variants. Both variants retain two WDFs in that tile, so overlapped data
requests cannot explain the gain. Predication removes another three groups
per tile. Folding byte offsets into coefficient offsets and reusing the
same physical index adds a further 7.2% in the measured replay. The inner
loop uses 14 IDX0 writes after these passes, down from 19. [Board evidence](../evidence/gpu-linear-replay.jsonl)

The 16.128 GMAC/s architectural bound assumes every lane issues a MAC each
clock. The packed indexed shader issues 231 groups for 64 MACs. After accounting for
padding to 591,765,504 executed MACs, its ideal issue time is 132.43 ms,
equivalent to 4.27 useful GMAC/s. The measured time leaves 48.39 ms above
that floor for launch, data service and other stalls. The 75 temporaries
round up to 76 per lane. The documented 1,792-word unified store allows
11 resident two-instance-group tasks, subject to common-store and slot
limits. These bounds reject the 7.5–9.5 GMAC/s estimate for the tested
program. That range would require fewer groups as well as fewer stalls.
The 148-job replay improves by 21.2% and reaches 19.4% of the hardware
integer phase ceiling. [Board evidence](../evidence/gpu-linear-replay.jsonl)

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

The packed program leads all nine shapes with the default SLC policy at
3.199 useful GMAC/s. The [operand-layout analysis](gpu-operand-layout.md)
explains the coefficient access counts and the CPU placement result.
