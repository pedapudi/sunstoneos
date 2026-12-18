# Retired: DMA0 startup adapter

This page described the separate `dma_startup.c` bootstrap layer. EL3 opens DMA0 in `apps/os/dma-open.c` and EL1 adopts it on first use in `apps/os/dma.c` ([dma.md](dma.md)). Evidence records in [dma-startup.jsonl](evidence/dma-startup.jsonl) cite this path.
