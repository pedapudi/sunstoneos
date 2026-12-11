# Exact mixed-width products through the Rogue coefficient store

Mimus multiplies signed 16-bit activation codes by signed 8-bit weight
codes and sums the products exactly. The raw replay keeps the original
148 job grids and model weights, and checks each output and completion tag
against CPU arithmetic. The indexed kernel spends 231 groups per 64 MACs.
Its ideal rate for these grids is 4.27 useful GMAC/s at 1008 MHz.
[Recognition grid replay](gpu-linear-replay.md)

## The multiply and the accumulator need full words

IMAD8 and IMAD16 execute in phase 0. IMAD8 selects a byte for each
input and IMAD16 selects a halfword. The selectors include the S2
addend. Putting a signed byte in an IMAD16 operand requires sign extension
to a halfword first. The product
`−32768 × −128` is +2²². A halfword cannot feed that result back for a
second accumulation, even if the first result is available in a full
register. Even if IMUL16 produces a full-width product, following it
with a separate wide phase-0 addition costs at least two groups per MAC.
The ideal rate would be 8.064 GMAC/s before layout, loop and output work.
[IMAD8](https://docs.imgtec.com/reference-manuals/powervr-instruction-set-reference/html/topics/integer-instructions/IMAD8.html), [IMAD16](https://docs.imgtec.com/reference-manuals/powervr-instruction-set-reference/html/topics/integer-instructions/IMAD16.html), [IMUL16](https://docs.imgtec.com/reference-manuals/powervr-instruction-set-reference/html/topics/integer-instructions/IMUL16.html)

SMADD32 reads full signed words and accumulates in phase 0. SMADD64 also
uses phase 0 and accepts a second word of accumulator input. Neither
instruction has a multiplicand subword selector. Mesa's lower-source map
in `src/imagination/pco/pco_isa.py:324–346,572–587` fits an indexed
coefficient in S0 or S2 with 3 bank and 11 index bits. S1 has 2 bank bits,
and S2 is already the SMADD32 addend. The legal layout uses a coefficient
weight in S0, an expanded activation in S1 and a wide partial sum in S2.
[SMADD32](https://docs.imgtec.com/reference-manuals/powervr-instruction-set-reference/html/topics/integer-instructions/SMADD32.html), [SMADD64](https://docs.imgtec.com/reference-manuals/powervr-instruction-set-reference/html/topics/integer-instructions/SMADD64.html)

## Expand operands once per workgroup tile

A 32-lane task produces 16 rows by 16 channels, eight outputs per lane.
The input storage stays packed. A producer lane loads four consecutive
depths and publishes their four sign-extended words at once. Two groups
of 16 producer lanes cover eight depths. The whole coefficient tile uses
`8 × (16 + 16) = 256` words. Four consecutive depths per row or channel
give each consumer a fixed base displacement and a lane-dependent
coefficient index. Each consumer reads its two activation vectors into
temporary registers, then feeds the coefficient weights to the two
rows of MACs. Uniform barriers order writes before reads and reads before
reuse. The register layout leaves eight running partial sums per lane.
Each int32 partial spans at most 504 terms, the largest multiple of eight
below the worst-case positive overflow at 512. The shader combines those
partials in the signed wide output. [Replay kernel](../../checks/pvr-compute-linear-unpacked.cl)

The raw CDM admits the local allocation within the 4,096-word common-store
limit, including system words. The replay needs 259. The offline compiler's
12-bit coefficient-count header can represent up to 4,095 words.
[Common-store admission](gpu-compute-local-memory.md)

The eight-deep layout uses 64 MAC groups, 15 index setup groups and
109 groups for operand preparation, data waits, dependencies and loop
control when SMADD32 reads coefficients directly. Materializing the
weights in temporaries costs 220 groups and reads each weight coefficient
once. The two output rows share the temporary value. The direct encoding
removes 32 moves, uses 188 groups and rereads each weight from the
coefficient store for the second row.

| Layout | Groups per 64 MACs | Coefficient words written per tile | Coefficient operands read per lane | Useful issue ceiling | SLC bypass | Default SLC |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Packed | 231 | 96 | 16 | 4.268 GMAC/s | 3.125 GMAC/s | 3.199 GMAC/s |
| Expanded, reused weight temporaries | 220 | 256 | 48 | 4.482 GMAC/s | 2.601 GMAC/s | 2.633 GMAC/s |
| Expanded, indexed SMADD32 | 188 | 256 | 80 | 5.245 GMAC/s | 2.385 GMAC/s | 2.410 GMAC/s |

The issue ceiling accounts for 591,765,504 padded MACs and 565,289,472
useful MACs at 1008 MHz. The direct layout saves 18.35 ms of ideal issue
time against the materialized layout. It takes 19.88 ms longer with the
default cache policy. Both
variants use the same SPIR-V, write the same coefficient words, and keep
the same two global loads and waits. The changed storage access trades
temporary reuse for extra common-store reads. Actual common-store latency
and residency have no separate counter in this test. The packed layout
gives the lowest elapsed time on all nine measured shapes and remains the
selected replay kernel. All three variants match the scalar reference,
including the +2³¹ boundary. [Board evidence](../evidence/gpu-linear-replay.jsonl)

## CPU placement bound

The qualified CPU-only recording takes 135.474 ms. Mimus assigns 55.473 ms
of the paired GEMM and expansion profile to 1,688,444,384 eligible MACs,
equivalent to 30.4 GMAC/s. It allocates a small punctuation share by MAC
count. An ideal exact GPU at 16.128 GMAC/s needs 104.69 ms for the same
eligible MACs even before launch, padding, tile initialization and readout.
With the other 80.001 ms from the measured CPU path, serial full offload
would therefore take at least 184.69 ms in that model. The packed replay
predicts a 2.37 ms saving, or 1.75% of total recognition time, mostly
from concurrent GPU slices of 16 subsampling channels and 48 feed-forward
expansion channels. The model assigns CPU
time by MAC count and assumes no contention, packing or readout cost.
The production recognition path keeps all layers on the CPU. See Mimus `e7e35f3a` in
`docs/sunstoneos-gpu-measured-budget.md` and `docs/status/sunstoneos-gpu.md`.
