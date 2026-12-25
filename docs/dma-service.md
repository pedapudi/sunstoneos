# Retired: DMA0 FreeRTOS service wrapper

<a id="an-optional-dma0-interrupt-replaces-tick-polling-between-dma-events"></a>
This page described the separate `dma_service.c` task and inter-process communication (IPC) wrapper. Direct Memory Access controller 0 (DMA0) channel 0 (I2S0 capture or playback) and channel 1 (RAM copy) now share one core-0 device owner task ([dma.md](dma.md), `apps/os/dma.c`). Evidence records in [dma-service.jsonl](evidence/dma-service.jsonl) cite this path.
