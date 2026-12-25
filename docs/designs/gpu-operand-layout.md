# Exact mixed-width products through the Rogue coefficient store

The Mimus speech recognizer multiplies signed 16-bit (`int16`) activation
codes by signed 8-bit (`int8`) weight codes and sums the products exactly. The
raw board replay in [gpu-linear-replay.md](gpu-linear-replay.md) keeps the
original 148 job grids and model weights from a recorded recognition run and
verifies every output sum and lane completion tag against CPU arithmetic. The
packed indexed kernel spends 231 instruction groups per 64 multiply-accumulate
(MAC) operations, giving an ideal issue rate of 4.27 useful billion MACs per
second (GMAC/s) at 1008 MHz.

This analysis tests whether expanding packed operands into full 32-bit words
once per workgroup tile in the PowerVR Rogue on-chip coefficient store improves
sustained throughput on A733 silicon, and derives the resulting CPU-versus-GPU
placement bound.

## The multiply and the accumulator need full words

In the Rogue Instruction Set Architecture (ISA), `IMAD8` and `IMAD16` execute
in Phase 0 only. `IMAD8` selects one byte per operand and `IMAD16` selects one
halfword per operand, including the `S2` addend. Passing a signed byte into
`IMAD16` requires sign extension to a halfword first. Moreover, the worst-case
product `−32768 × −128` equals `+2²²`, which overflows a 16-bit halfword and
cannot feed back into `IMAD16` for a second accumulation even when the first
product lands in a 32-bit register. Using `IMUL16` for a full-width product
followed by a separate 32-bit Phase 0 addition costs at least two instruction
groups per MAC, lowering the ideal rate to 8.064 GMAC/s before layout, loop,
and output instructions. See the PowerVR ISA references for
[IMAD8](https://docs.imgtec.com/reference-manuals/powervr-instruction-set-reference/html/topics/integer-instructions/IMAD8.html),
[IMAD16](https://docs.imgtec.com/reference-manuals/powervr-instruction-set-reference/html/topics/integer-instructions/IMAD16.html),
and
[IMUL16](https://docs.imgtec.com/reference-manuals/powervr-instruction-set-reference/html/topics/integer-instructions/IMUL16.html).

`SMADD32` reads full signed 32-bit words and accumulates in Phase 0, and
`SMADD64` adds a second accumulator input word in Phase 0. Neither instruction
provides subword operand selectors. Mesa's lower-source encoding table
(`src/imagination/pco/pco_isa.py:324–346,572–587`) permits an indexed
coefficient register in `S0` or `S2` (3 bank bits and 11 index bits), while
`S1` has only 2 bank bits and `S2` holds the `SMADD32` addend. A valid encoding
with direct coefficient reads therefore places a weight coefficient in `S0`, an
expanded activation temporary in `S1`, and the running partial sum in `S2`. See
[SMADD32](https://docs.imgtec.com/reference-manuals/powervr-instruction-set-reference/html/topics/integer-instructions/SMADD32.html)
and
[SMADD64](https://docs.imgtec.com/reference-manuals/powervr-instruction-set-reference/html/topics/integer-instructions/SMADD64.html).

## Expand operands once per workgroup tile

Each 32-lane hardware task computes a 16-row by 16-channel output tile (eight
outputs per lane) while global DRAM inputs remain packed. Each producer lane
loads four consecutive depth elements and writes four sign-extended 32-bit
words to the on-chip coefficient store. Two groups of 16 producer lanes cover
eight depth steps, occupying `8 × (16 + 16) = 256` coefficient words per tile.
Storing four consecutive depth steps per row or channel gives every consumer
lane a fixed base offset plus a lane-dependent coefficient index. Each consumer
loads its two activation vectors into temporary registers and streams the
weight coefficients into two rows of MACs. Uniform workgroup barriers order
tile writes before reads and reads before tile reuse. Each lane maintains eight
32-bit running partial sums, flushing every 504 terms (the largest multiple of
eight below the worst-case signed 32-bit positive overflow at 512 terms) into
exact signed 64-bit outputs ([pvr-compute-linear-unpacked.cl](../../checks/pvr-compute-linear-unpacked.cl)).

The Compute Data Master (CDM) admits local common-store allocations up to 4,096
words including system-value coefficients, and the offline compiler's 12-bit
coefficient header represents up to 4,095 words
([gpu-compute-local-memory.md](gpu-compute-local-memory.md)). The expanded
replay requires 259 words total.

When `SMADD32` reads weights directly from the coefficient store, the
eight-deep tile uses 64 MAC groups, 15 index-setup groups, and 109 groups for
operand preparation, data waits, dependencies, and loop control (188 groups
total). Copying weight coefficients into temporary registers first costs 220
groups total because it adds 32 moves, while reading each weight coefficient
once and sharing it across two output rows. The direct encoding eliminates
those 32 moves at the cost of reading every weight from the coefficient store a
second time for the second row.

| Layout | Groups per 64 MACs | Coefficient words written per tile | Coefficient operands read per lane | Useful issue ceiling | SLC bypass | Default SLC |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Packed | 231 | 96 | 16 | 4.268 GMAC/s | 3.125 GMAC/s | 3.199 GMAC/s |
| Expanded, reused weight temporaries | 220 | 256 | 48 | 4.482 GMAC/s | 2.601 GMAC/s | 2.633 GMAC/s |
| Expanded, indexed SMADD32 | 188 | 256 | 80 | 5.245 GMAC/s | 2.385 GMAC/s | 2.410 GMAC/s |

The useful issue ceiling reflects 591,765,504 padded MACs and 565,289,472
useful MACs at 1008 MHz. Although the direct indexed layout reduces ideal issue
time by 18.35 ms relative to the materialized-temporary layout, it runs 19.88
ms slower on hardware with the default System-Level Cache (SLC) policy. Both
expanded variants compile from the same SPIR-V intermediate representation,
write the same 256 coefficient words, and issue the same two global loads and
waits, differing only in trading temporary reuse for 32 extra coefficient-store
reads per lane. Because this test has no dedicated counter for common-store
latency or task residency, it measures only the combined elapsed-time penalty.
The packed layout finishes fastest on all nine matrix shapes and remains the
selected replay kernel. All three variants match scalar CPU arithmetic,
including the `+2³¹` signed 32-bit overflow boundary
([gpu-linear-replay.jsonl](../evidence/gpu-linear-replay.jsonl)).

## CPU placement bound

On the same A733 board, the qualified CPU-only recognition run completes in
135.474 ms. Mimus's paired matrix-multiplication (GEMM) and feed-forward
expansion profile accounts for 55.473 ms covering 1,688,444,384 eligible MACs
(30.4 GMAC/s on the eight-core CPU), including a small punctuation share
assigned by MAC count. Even an ideal exact integer GPU running at the full
16.128 GMAC/s Phase 0 issue ceiling would need 104.69 ms for those eligible
MACs before dispatch overhead, padding, tile initialization, and readout. Added
to the remaining 80.001 ms of CPU work, serial full GPU offload would take at
least 184.69 ms. Modeling concurrent CPU and GPU slices using the measured
packed replay rate predicts at most a 2.37 ms saving (1.75% of total
recognition time), mostly from offloading 16 subsampling channels and 48
feed-forward expansion channels while ignoring memory contention, operand
packing, and readout overhead. This estimate explains why
[CPU recognition remains the default](../recognition-dispatch.md). The
[checked GPU path](../status/mimus.md#checked-gpu-path) also recomputes the
results on the CPU, so its measured latency includes verification. The
original cost model is in the separate Mimus repository at `e7e35f3a`.
