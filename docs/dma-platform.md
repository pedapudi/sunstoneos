# Retired: DMA0 platform preparation layer

This page described the separate `a733_dma_platform.c` layer. DMA0 adoption, parent-clock checks (`a733_dma_parents_valid` in `drivers/dma/a733_dma.c`), and retirement now live directly in the DMA0 device owner ([dma.md](dma.md), `apps/os/dma.c`). Evidence records in [dma-platform.jsonl](evidence/dma-platform.jsonl) cite this path.
