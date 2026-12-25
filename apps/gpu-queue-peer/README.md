# A second trusted GPU application

`gpu-queue-peer` is a trusted peer task that joins an owner application's raw
GPU compute context and submits independent 65-element 32-bit vector-addition
jobs over the same shared allocations. It runs as a separate FreeRTOS task
inside the owner's address space. The owner explicitly opts in by linking
`GPU_QUEUE_PEER_COMPOSITION(program)` (for example in
[gpu-lifecycle](../gpu-lifecycle/README.md)), which consents to sharing that
compiled shader program and its GPU memory leases. Admission places the peer on
the owner's first worker core, so the owner's main task must declare a fixed
core via `ss_main_task`.

## Sharing and recovery behavior

After the owner releases it (`gpu_queue_peer_release`), `gpu_queue_peer_main`
calls `gpu_queue_context_join` to attach to the owner's context and obtain the
output lease (index 0) and input lease (index 1). The peer reads and writes
starting at byte offset 1,024 (`PEER_OFFSET`), while the owner uses offset 0,
keeping write ranges disjoint and preventing data races across the shared
address space.

The peer fills 65 input pairs (`a = 11, b = 5, c = 3`), submits sequence 1
(retrying `GPU_QUEUE_PARKED` for up to 50 ticks), signals acceptance to the
owner, and waits up to 4,000 ticks for completion. If hardware recovery resets
the in-flight job (`GPU_QUEUE_FAULT` with `GPU_QUEUE_RESET`), the peer records
the reset count, fills fresh inputs (`a = 13, b = 7, c = 1`), and submits
sequence 2 because the driver never replays reset work automatically. On
completion, the peer verifies all 65 output sums (`16*i + 3` for sequence 1 or
`20*i + 1` for sequence 2) before publishing completion.

Each task owns its private submission slot and completion queue, while global
context creation, open, close, recovery coordination, and final application
exit remain owned by the primary application.

## Qualification status

Linked into `gpu-lifecycle` (`SUNSTONE_GPU_LIFECYCLE_PEER=ON`, default), this
peer has executed on both A733 boards. Port 3-3 verified ten-cycle owner
execution with a concurrent peer job and clean retirement
([gpu-owner-events.jsonl](../../docs/evidence/gpu-owner-events.jsonl)), and
port 3-1 verified injected-timeout recovery where the peer observed
`GPU_QUEUE_RESET`, resubmitted fresh inputs, and verified all 65 sums
([status/gpu.md](../../docs/status/gpu.md)). Uncontrolled hardware-hang
recovery with outstanding Direct Memory Access (DMA) remains open.
