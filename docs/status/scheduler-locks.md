# FIFO kernel locks and interrupt-mask attribution

**Status: implemented.**

The port serializes the global task and ISR locks with FIFO tickets.
Recursive acquisition on the same CPU reserves no additional ticket.
The partitioned scheduler uses separate hashed locks for queue, stream
buffer and event group operations. The optional unmasked task-lock
prewait is off by default. [Port implementation](../../patches/freertos-smp-c.patch) ·
[Object locking design](../designs/scheduler-partitioned.md#object-locks-queues-event-groups-and-stream-buffers-lock-their-own-object)

## Capabilities

| Capability | Status | Key figure | Evidence and design |
| --- | --- | --- | --- |
| Global task and ISR ticket locks | board-demonstrated | In the matched eight-core load on port 3-1, task-lock wait reached 29.625 µs and masking reached 33.792 µs with ticket locks. The test-and-set control reached 137.625 and 127.667 µs | `1793575947324491365-4f50a160`, `1793576137408460593-a3232b16` in the [lock records](../evidence/scheduler-locks.jsonl) |
| Diagnostic attribution | board-demonstrated | The recorder names entry and exit sites for retained lock and mask intervals. The ticket-lock comparison's longest masking span ran from `ulTaskGenericNotifyTake` to `FreeRTOS_Yield` | [Lock records](../evidence/scheduler-locks.jsonl) · [Recorder scope](../designs/scheduler-latency-measurement.md) |
| 25 µs task-lock wait and masking budgets | open | A separate partitioned PMU fixture measured a public lock-wait maximum of 9.792 µs and a post-start mask interval of 86.250 µs on CPU4. The two fixtures exercise different paths and neither bounds the current worst case | `1794497365941804086-44d410dc` in the [PMU records](../evidence/scheduler-latency-measurement.jsonl) |

## Open work

1. Measure ticket acquisition under contention on the board. The
   [recorder model](../../checks/latency-recorder.c) checks that the aggregate
   wait and global task-lock FIFO trace use the same interval. The
   [recorder scope](../designs/scheduler-latency-measurement.md) distinguishes
   this interval from the full wrapper and masking costs.
2. Measure complete masked spans through scheduler startup, owner
   maintenance, context restoration and the final mask-open boundary.
   Use the [latency status](latency.md) for workload and budget details.

## Evidence

Board results with a queue entry are records in `docs/evidence/scheduler-locks.jsonl`, added with `tools/evidence.py add`.
