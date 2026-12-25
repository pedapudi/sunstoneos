# Verify native DMA interrupts and an idle owner

This application checks that the Direct Memory Access controller 0 (DMA0) owner stays idle without polling when no transfer is active, completes RAM copies by interrupt, preserves adjacent cache-line bytes on unaligned copies and retires cleanly.

Configure with `-DSUNSTONE_A733_OS=ON -DSUNSTONE_APPLICATION=dma-events` and build the `sunstone-a733-os-dma-events` target. The image runs in RAM with no input file or storage writes. Exception Level 3 (EL3) startup opens DMA0 before Exception Level 1 (EL1) starts, and the OS copy service uses channel 1 ([DMA reference](../../docs/dma.md)).

The main task runs on core 6 and spawns a worker on `ss_worker_cores()`. The worker opens the copy service, owns the two 4,096-byte pages and waits for replies and completion with `ss_dma_wait_until`. After opening and settling for 1 s, the worker measures a second 1 s idle window and checks that the owner stays blocked with zero wakes, timeouts or interrupts. It then submits a full 4,096-byte copy and a 1,025-byte copy from source offset 77 to destination offset 157, verifies all 5,121 copied bytes and both untouched destination margins (`0xa5`), and confirms each job completed by interrupt with zero deadline expiries. Finally, it reaps, closes and retires the service before notifying main to publish the result.

The [host decoder](host.py) validates the version-2 [report](report.h). [Board evidence](../../docs/evidence/memory-dma.jsonl) records the physical transfers on port 3-3 (`1797991683794349139-64b8d53c`). The [consumer check](../../checks/dma-events.py) models corruption, deadline expiry and idle wakeups, and the [owner check](../../checks/dma-audio-owner.py) exercises DMA0 and audio ownership against modeled registers.
