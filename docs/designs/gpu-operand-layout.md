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
For a four-deep tile, the 16 weights per depth and 16 activations per
depth occupy `4 × (16 + 16) = 128` full coefficient words. An eight-deep
tile would use 256 words and exceed the raw local-program ABI limit of
240. The tile keeps input storage packed and chooses one producer lane
per expanded operand. Once the task publishes the tile, every consumer
uses the sign-extended coefficient word. Four consecutive depths per
row or channel give each lane a fixed base displacement and a lane-dependent
coefficient index. A uniform barrier orders reads after writes and precedes
reuse of the tile. The register layout leaves eight running partial sums
per lane. An int32 partial covers at most 508 terms with four-term tiles,
followed by the existing signed wide reduction.

The paper issue model assigns 32 groups to arithmetic per tile. There
are about four groups for loads and their waits, eight for sign extension,
eight for publication, eight to read the activation fragment, three for
index setup and 7–15 for address and loop work. This is 70–78 groups per
32 MACs with direct coefficient weights, or 86–94 groups with 16 separate
weight reads. The estimates allow for serialized coefficient accesses and
exclude output and dispatch work. With the recorded ratio of useful to
padded work, the useful issue ceilings would be 6.3–7.0 and 5.2–5.7 GMAC/s.
Both ceilings are below the 16.128 GMAC/s bound of one phase-0 MAC per
lane per clock with 16 lanes at 1008 MHz.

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
