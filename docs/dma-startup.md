# Retired: DMA0 startup adapter

This page described the separate `dma_startup.c` bootstrap layer. EL3 opens DMA0 in `apps/os/dma-open.c` and EL1 adopts it on first use in `apps/os/dma.c` ([dma.md](dma.md)). Evidence records in [dma-startup.jsonl](evidence/dma-startup.jsonl) cite this path.

## One physical counter history covers admission and register locks

The counter-skew record in [counter-skew.jsonl](evidence/counter-skew.jsonl) cites this heading. It compared ordered
counter reads across every pair of the eight cores, 2.8 million handoffs, and found no reading below the previous
core's. On that result a time read keeps no history: `a733_counter_clock_now` in
[platform/a733/counter_clock.c](../platform/a733/counter_clock.c) returns the counter read between an instruction barrier and a dependent load.
