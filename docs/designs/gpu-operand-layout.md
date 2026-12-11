# Exact mixed-width products through the Rogue coefficient store

Mimus multiplies signed 16-bit activation codes by signed 8-bit weight
codes and sums the products exactly. The raw replay keeps the original
148 job grids and model weights, and checks each output and completion tag
against CPU arithmetic. The indexed kernel spends 231 groups per 64 MACs.
Its ideal rate for these grids is 4.27 useful GMAC/s at 1008 MHz.
[Recognition grid replay](gpu-linear-replay.md)

## The multiply and the accumulator need full words

IMAD8 and IMAD16 execute in phase 0. Their element fields select a byte
or halfword for each of S0, S1 and S2, including the addend. The product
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

The initial paper model for a four-deep tile assigned 32 groups to
arithmetic, four to loads and waits, eight to sign extension, eight to
publication, eight to activation reads, three to index setup and 7–15
to address and loop work. It predicted 70–78 groups per 32 MACs with direct
weights, or 86–94 with 16 materialized weight reads. The four-deep
capture needed 135 groups even with direct weights. The estimate counted
source-level vectors and missed scalar copies, dependency moves and
index changes after register allocation.

The eight-deep capture retains 64 MAC groups, 15 index setup groups, and
109 groups for operand preparation, data waits, dependencies and loop
control. The same SPIR-V needs 220 groups with the reads materialized and
188 with indexed coefficients in SMADD32 S0. The compiler removes 32
weight reads and lowers the number of temporaries from 70 to 67.
Rereading each coefficient for a second row can increase coefficient-store
service. At 1008 MHz and 16 lanes, 188 groups and the recorded padded
work of 591,765,504 MACs imply 107.78 ms ideal issue time. This is 5.245
useful GMAC/s for the 565,289,472 valid MACs, below the hardware phase-0
bound of 16.128 GMAC/s.

## CPU placement bound

The qualified CPU-only recording takes 135.474 ms. Mimus assigns 55.473 ms
of the paired GEMM and expansion profile to 1,688,444,384 eligible MACs,
equivalent to 30.4 GMAC/s. It allocates a small punctuation share by MAC
count. An ideal exact GPU at 16.128 GMAC/s needs 104.69 ms for the same
eligible MACs even before launch, padding, tile initialization and readout.
With the other 80.001 ms from the measured CPU path, serial full offload
would therefore take at least 184.69 ms in that model. The per-layer
decision also needs an estimate of how much useful work can overlap a
dependent call's CPU remainder. See Mimus `e7e35f3a` in
`docs/sunstoneos-gpu-measured-budget.md` and `docs/status/sunstoneos-gpu.md`.
