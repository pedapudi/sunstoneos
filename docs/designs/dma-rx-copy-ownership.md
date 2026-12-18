# Retired: DMA cyclic receive staging copy

This page described the intermediate staging-buffer copy used by the retired `a733_dma_controller.c` cyclic path. Cyclic I2S0 receive in `apps/os/audio.c` now copies each verified period directly once into the client ring under a one-period guard and pre/post DMA position checks ([i2s.md](../i2s.md)). Evidence records in [dma-rx-copy-ownership.jsonl](../evidence/dma-rx-copy-ownership.jsonl) cite this path.
