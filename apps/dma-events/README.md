# Verify native DMA interrupts and an idle owner

Build `sunstone-a733-os-dma-events` with `SUNSTONE_A733_OS=ON` and
`SUNSTONE_APPLICATION=dma-events`. The returning image runs in RAM without
input or storage writes. EL3 opens DMA0 before EL1 starts. The OS copy
service uses channel 1. A worker owns the pages and waits for command
replies and transfer completion with `ss_dma_wait_until`. The main task
supervises the worker and checks retirement before publishing the result.
The worker can run on any eligible core except the main task's core.
The report does not track migrations.

After the service opens and settles, the application observes one idle
second with no wake, timeout or interrupt. It submits a full 4,096-byte
copy and a 1,025-byte copy from offset 77 to offset 157. It checks all
5,121 copied bytes and both untouched margins in the second destination.
Each job must complete by interrupt without a deadline expiry. The owner
must drain the channel and retire before the image returns.

The [decoder](host.py) checks the version 2 [report](report.h).
[Board evidence](../../docs/evidence/memory-dma.jsonl) records the physical
transfers. The [consumer check](../../checks/dma-events.py) models data
corruption, expiry and idle wakeups. The [owner check](../../checks/dma-audio-owner.py)
exercises DMA and audio ownership against modeled registers.
