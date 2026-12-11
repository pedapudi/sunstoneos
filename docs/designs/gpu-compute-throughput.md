# PowerVR compute throughput

## Comparing compiler output on the board

The `gpu-throughput` test application loads four immutable programs into raw GPU contexts. Each of two kernel sources is compiled with pinned Mesa `86c7176d` and with the SunstoneOS PCO overlay. Each pair shares the linked image, data, grid, submission path and GPU operating point. The application warms each program twice, measures sixteen jobs from kick to interrupt completion, and compares every output word with CPU arithmetic. The board result and its 72-job receipt are in [gpu-compute-throughput.jsonl](../evidence/gpu-compute-throughput.jsonl), entry `1796951813739395365-db674bcc`.

The kernel's output is binding zero, which PDS writes to unified registers 2–3. The FP32 program reads its input pointer from registers 0–1 using the grid-inline ABI. The integer program uses the grid ABI, where those registers hold the address of a per-job record with the weight pointer, activation pointer, shape, strides and verification tag. See `drivers/gpu/pvr_compute_job.c:155–199` and `drivers/gpu/pvr_compute_queue.c:175–233`.

The FP32 kernel runs two independent fused multiply-add chains per lane. Each of 2,048 workgroups has 32 lanes, and each lane executes 512 multiply-adds. The initial values and every intermediate result are exactly representable in FP32. The BXM-4-64 has sixteen pipelines with two FP32 multiply-add phases. At 1008 MHz its peak is 32.256 billion multiply-accumulates per second. Mesa's `src/imagination/pco/pco_map.py:896–925` describes the source and output paths for both phases. The overlay uses those paths when two adjacent instructions have compatible group execution and disjoint register dependencies. The hardware still issues control flow and memory instructions in other groups.

The straight-line FP32 comparison builds the looped and fully expanded sources with the same grouping overlay. The expanded program preserves all 256 ordered steps of each chain. The allocator reuses two physical temporaries through the interior of the arithmetic. After allocation the grouper emits 255 dual FMAD groups bracketed by two single FMADs, with no loop control or copies between them. The whole program has 278 groups including loads, stores and waits. At one group per lane per clock its issue ceiling is 29.703 GMAC/s, or 1.130 ms per 33,554,432 MACs before dispatch and stalls.

The exact integer kernel is the linear-layer shader from mimus revision `f0f39344788c656ed0e5c20818e00b1bd054db84`, `sunstoneos/shaders/pvr_mimus_linear.cl`. Its 128 rows and 128 channels form complete tiles. Each output is a signed 64-bit sum of 1,024 int16-by-int8 products. The inputs include results beyond signed 32-bit range, and the test also checks each lane's completion tag. Mesa's `src/imagination/pco/pco_map.py:1272–1311,2339–2358` maps `IMADD32` to phase 0. The overlay removes the width-zero select when a bitfield extract has a statically nonzero width, using Mesa's existing bitwise phases. The FP32 peak supplies the common denominator for both kernels.

The raw queue writes one CDM command and one timeline UPDATE per job. The same firmware interface supports a single KICK for several pairs. See [GPU fast path](gpu-fast-path.md#firmware-contract) for the queue publication and interrupt contract.

## Issue and wait limits

| Kernel | Executed groups per loop block | Baseline GMAC/s | Overlay GMAC/s | Share of FP32 peak with overlay |
| --- | ---: | ---: | ---: | ---: |
| Two FP32 multiply-add chains, 16 MACs per block | 33 → 26 | 7.6280 | 9.3478 | 28.98% |
| Exact int16 × int8 accumulation, 64 MACs per block | 216 → 184 | 0.7937 | 0.8005 | 2.48% |

The looped program measures 9.351 GMAC/s against its 9.92 GMAC/s issue ceiling. The straight-line program measures 15.319 GMAC/s, 51.6% of its 29.703 GMAC/s issue ceiling and 47.49% of the hardware FP32 peak. It uses nearly all groups for multiply-adds and keeps both accumulators in place. Its mean job time is 2.190 ms, against the 1.130 ms issue floor before dispatch and stalls. The timings include instruction fetch and dependent execution. See [gpu-compute-throughput.jsonl](../evidence/gpu-compute-throughput.jsonl), entry `1796958622387828007-ffc6f521`.

The integer loop has 64 single-phase multiplies, 32 bitfield extractions and 12 loads with 12 explicit WDF waits. Its issue ceiling is 5.61 GMAC/s. The measured rate is 14% of that ceiling, and mean job time changes from 21.138 to 20.959 ms with overlapping sample ranges. The older 2.61 GMAC/s recognition figure covers different grids and is recorded separately. The direct empty-job interval is about 0.1 ms, while the integer jobs take about 21 ms. The unpartitioned interval includes load waits, shader occupancy and other device work. The pinned scheduler places WDF after the dependent access (`pco_schedule.c:26–52`). In the measured integer loop, most following instructions overwrite a source address register before they reach independent arithmetic. Safely moving those waits would require documented lifetime rules for those addresses.
