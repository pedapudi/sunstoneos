# Retired: DMA0 memory ownership and cache adapter

This page described the separate `dma_memory.c` and `dma_native.c` layers. DMA0 mapping checks and cache maintenance now live directly in the DMA0 device owner ([dma.md](dma.md), `apps/os/dma.c`).
