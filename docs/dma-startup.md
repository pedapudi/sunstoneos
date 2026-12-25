# Retired — DMA0 startup adapter

This page described the separate `dma_startup.c` bootstrap layer. Secure EL3 now opens Direct Memory Access controller 0 (DMA0) in `apps/os/dma-open.c`, and EL1 adopts it on first use in `apps/os/dma.c` ([DMA reference](dma.md)). Evidence records in [dma-startup.jsonl](evidence/dma-startup.jsonl) cite this path.

## One physical counter history covers admission and register locks

The counter-skew record in [counter-skew.jsonl](evidence/counter-skew.jsonl) cites this heading. Ordered counter reads across every pair of the eight cores (2.8 million handoffs) found no reading below the previous core's value. Because the architectural counter stays monotonic across cores, `a733_counter_clock_now` in [platform/a733/counter_clock.c](../platform/a733/counter_clock.c) keeps no shared history and returns the counter read between an instruction synchronization barrier (`ISB`) and a dependent load.
