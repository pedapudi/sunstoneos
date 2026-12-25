# PowerVR compute throughput

This document explains how compiler instruction grouping, dependency spacing,
and cooperative on-chip staging affect compute throughput on the Allwinner A733
PowerVR BXM-4-64 MC1 GPU. All measured rates come from port 3-1 board runs at
1008 MHz recorded in [compute evidence](../evidence/gpu-compute-throughput.jsonl).

## Comparing compiler output on the board

The `gpu-throughput` benchmark application loads a 32-bit floating-point (FP32)
program pair and an exact signed-integer program pair into four raw GPU
contexts. Within each pair, both compiled variants share the same OS image,
input data, workgroup grid, submission path, and GPU operating point. Each
program warms up twice, measures sixteen timed jobs from firmware KICK to
interrupt completion, and checks every output word against CPU reference
arithmetic. A passing run records 72 completed jobs in its retirement receipt.

Every kernel receives its output buffer address through binding zero, which the
Programmable Data Sequencer (PDS) writes into Unified Shading Cluster (USC)
registers 2 and 3. The FP32 kernels read their input pointer from registers 0
and 1 under the grid-inline Application Binary Interface (ABI). The integer
kernels use the grid argument layout, where registers 0 and 1 hold the GPU
address of a per-job parameter record containing the weight pointer, activation
pointer, matrix dimensions, strides, and verification tag. The
coefficient-staged integer kernel uses the local-memory ABI to reserve on-chip
common-store space. These dispatch layouts are built by
`pvr_compute_job_grid_pds_abi`, `pvr_compute_job_grid_inline`, and
`pvr_compute_job_common_words` in
[pvr_compute_job.c](../../drivers/gpu/pvr_compute_job.c) and
[pvr_compute_queue.c](../../drivers/gpu/pvr_compute_queue.c).

The FP32 benchmark computes fused multiply-add (FMAD) accumulator chains per
lane. Each of 2,048 workgroups contains 32 lanes, and each lane executes 512
multiply-accumulate (MAC) operations whose initial values and intermediate sums
are exact in IEEE-754 binary32. The BXM-4-64 MC1 contains 16 Arithmetic Logic
Unit (ALU) pipelines, each with two FP32 multiply-add phases (Phase 0 and
Phase 1). At 1008 MHz its theoretical peak is 32.256 billion MACs per second
(GMAC/s). Mesa's `src/imagination/pco/pco_map.py:896–925` defines the source
and output paths for both phases. The repository's PCO compiler overlay pairs
two adjacent FP32 instructions into one dual-issue group when they share
compatible execution controls and have disjoint register dependencies. Control
flow and memory instructions execute in separate instruction groups. See the
[BXM-4-64 specifications](https://www.imaginationtech.com/product/img-bxm-4-64-mc1/).

The straight-line FP32 comparison compiles both the looped source and an
unrolled straight-line source with the same PCO grouping overlay. The unrolled
two-chain kernel preserves all 256 ordered steps of each chain and reuses two
physical temporary registers across the inner arithmetic. After register
allocation, the grouper emits 255 dual-issue FMAD groups bracketed by two
single-issue FMAD groups, with no loop branches or register-copy instructions
between them. Including loads, stores, and waits, the program contains 278
instruction groups. Issuing one group per 32-lane task per clock yields an
ideal issue ceiling of 29.703 GMAC/s, or 1.130 ms for all 33,554,432 MACs
before dispatch overhead and pipeline stalls.

The exact integer fixture uses the linear-layer shader from Mimus revision
`f0f39344788c656ed0e5c20818e00b1bd054db84`
(`sunstoneos/shaders/pvr_mimus_linear.cl`) as its control. Its 128 rows and 128
output channels align cleanly to workgroup tiles. Each output is an exact
signed 64-bit sum of 1,024 signed 16-bit (`int16`) by signed 8-bit (`int8`)
products. The test inputs exercise sums that exceed signed 32-bit range, and
the host check verifies every lane's completion tag alongside every sum.

The raw compute queue writes one Compute Data Master (CDM) command and one
timeline `UPDATE` per job. The same firmware interface can also chain multiple
dispatches under one KICK, as described in
[GPU fast path](gpu-fast-path.md#firmware-contract).

## Issue and wait limits

| Kernel | Measured GMAC/s | Kernel issue ceiling in GMAC/s | Share of issue ceiling | Share of FP32 peak |
| --- | ---: | ---: | ---: | ---: |
| Two FP32 chains with a loop | 9.351 | 9.92 | 94.3% | 29.0% |
| Two straight-line FP32 chains | 15.319 | 29.703 | 51.6% | 47.5% |
| Four straight-line FP32 chains | 18.657 | 29.281 | 63.7% | 57.8% |
| Eight straight-line FP32 chains | 20.317 | 28.474 | 71.4% | 63.0% |
| Full-range exact int16 × int8 with cooperative coefficient staging | 2.724 | — | — | 8.45% |

Every straight-line FP32 variant updates its accumulators in place. Interleaving
four chains places one independent group between consecutive writes to the same
accumulator. Interleaving eight chains places three independent groups between
writes and holds four disjoint register pairs in the inner sequence. The
eight-chain kernel contains 255 dual-issue FMAD groups and two single-issue
FMAD groups (290 groups total), uses 13 temporary registers, and incurs zero
register spills. Its 1.178 ms ideal issue floor leaves 0.473 ms out of the
measured 1.652 ms for dispatch overhead and hardware stalls. Measured
throughput increases as recurrence distance grows even while the whole-program
issue ceiling drops slightly, confirming that back-to-back register
dependencies stall the ALU pipeline. These measurements do not separate
instruction fetch, task occupancy, and residual dependency stalls
(`1796958622387828007-ffc6f521`, `1796959110573278282-f6faa44a`, and
`1796959549358598354-753fce77` in
[compute evidence](../evidence/gpu-compute-throughput.jsonl)).

### Exact integer arithmetic

In the PowerVR Rogue Instruction Set Architecture (ISA), `IMAD8` and `IMAD16`
execute in Phase 0 only. Their operand selectors choose one byte or one
halfword per operand, and the documented narrow forms multiply two operands of
the same width without packing multiple signed products into one instruction.
Mesa also maps signed 32-bit multiply-add (`IMADD32`) to Phase 0 only. At one
integer MAC per pipeline per clock across 16 pipelines at 1008 MHz, the
instruction-issue ceiling is 16.128 GMAC/s. The tested shaders widen operands
to 32 bits, and no board measurement exists for the narrow integer opcodes. See
Mesa `src/imagination/pco/pco_map.py:1272–1311,2339–2358`,
`pco_isa.py:1010–1037,1471–1516`,
[IMAD8](https://docs.imgtec.com/reference-manuals/powervr-instruction-set-reference/html/topics/integer-instructions/IMAD8.html),
and
[IMAD16](https://docs.imgtec.com/reference-manuals/powervr-instruction-set-reference/html/topics/integer-instructions/IMAD16.html).

Precision bounds dictate which floating-point pipelines can execute exact
integer dot products.

- **Signed `int8 × int8` in FP32.** Every `int8` value fits exactly in FP32,
  and a block of up to 1,024 products has a worst-case magnitude of
  `1024 × 128² = 2²⁴`. Because IEEE-754 binary32 has a 24-bit significand
  (including the implicit leading bit), FP32 accumulates up to 1,024 exact
  `int8 × int8` terms before integer block reduction.
- **Signed `int16 × int8` in FP32.** The worst-case product magnitude is
  `32768 × 128 = 2²²`, which limits a guaranteed exact FP32 accumulation block
  to four terms before integer reduction.
- **Signed `int8 × int8` in FP16.** IEEE-754 binary16 has an 11-bit
  significand and cannot represent the `int8` product `127² = 16,129` without
  rounding.

These arithmetic limits allow exact dual-issue FP32 execution for `int8`
workloads, while mixed-width `int16 × int8` workloads require either Phase-0
integer accumulation or frequent block conversion and reduction.

The original integer control loop executes 64 single-phase multiplies, 32
bitfield extracts, and 12 global loads with 12 Wait-for-Data-Fence (`WDF`)
waits per lane. The PCO compiler overlay removes a redundant zero-width select
for statically nonzero extract widths and keeps independent load address
registers live across register allocation so pairs of loads can overlap using
both hardware data request counters (`DRC0` and `DRC1`). Six overlapped
`LD0 LD1 WDF0 WDF1` sequences raise control throughput from 0.797 to 0.837
GMAC/s inside the same board image while preserving the lane-private memory
access pattern and all 12 waits (`1796958842256525822-0123391a` in
[compute evidence](../evidence/gpu-compute-throughput.jsonl)).

The cooperative coefficient-staged integer shader loads each four-element depth
tile into 80 words of on-chip common store. Each workgroup executes two global
load groups and two `WDF` waits, fetching 80 words across 48 lane requests
whereas the lane-private control fetches 384 words across 384 lane requests.
The 32 lanes read the shared tile through indexed coefficient accesses with
uniform workgroup barriers separating tile writes from tile reuse.

For full-range `int16 × int8` operands, 512 copies of `−32768 × −128` sum to
`+2³¹`, overflowing signed 32-bit integers. The largest overflow-safe `int32`
block aligned to a four-element depth tile is 508 terms. The 1,024-deep fixture
accumulates two 508-term blocks plus an eight-term tail, tracking upper bits
and low-word carries to form exact signed 64-bit sums. On port 3-1, this kernel
verified `+2³²` at the exact boundary and reached 2.724 GMAC/s, or 16.9% of the
16.128 GMAC/s integer Phase-0 ceiling (`1796968353283455602-a2c000ff` in
[compute evidence](../evidence/gpu-compute-throughput.jsonl)). It allocates 92
temporary registers per lane, giving a register-only residency ceiling of nine
32-lane tasks. The [recognition grid comparison](gpu-linear-replay.md) measures
common-store indexing overhead and non-issue stalls across real speech model
matrix shapes.
