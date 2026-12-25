# GPU client command transport

The client command transport (`drivers/gpu/pvr_cccb.c`, `include/pvr_cccb.h`) implements the PowerVR Client Command Control Buffer (CCCB), a per-context circular ring that carries GPU task commands and synchronization records, and notifies the firmware via a `KICK` command on the [kernel command queue](gpu-queues.md) (Kernel Command Control Buffer, or KCCB). It is **implemented, host-tested (`checks/pvr-cccb.py`), and board-demonstrated** across raw compute, recorded-frame replay, and live Vulkan graphics, compute, and transfer workloads ([GPU status](status/gpu.md)).

Readers should be familiar with ring buffers and device drivers. Accepting a `KICK` confirms only that firmware consumed the doorbell notification. Actual GPU task completion is tracked separately through firmware timeline `UPDATE` words and interrupts.

## Format an unattached ring before admitting commands

`pvr_cccb_init()` records the KCCB epoch, the 8-byte-aligned 32-bit firmware context address, ring callbacks, ring size, and an absolute deadline without touching memory. Calling `pvr_cccb_poll()` then formats and publishes the 32-byte control block (`PVR_CCCB_CONTROL_BYTES`), initializing the write, read, and dependency cursors to `0` and the wrap mask to `size - 1`.

Supported ring sizes are powers of two from `256` bytes through `32,768` bytes (`PVR_CCCB_MAX_BYTES`), allowing compact 2 KiB rings for render and transfer contexts and 16 KiB rings for batched Vulkan compute contexts (`platform/a733/gpu_vulkan_engine.c`) while matching the pinned Linux driver's 40-byte headers (`PVR_CCCB_HEADER_BYTES`) and 8-byte command alignment. (Although an upstream header comment mentions 16-byte alignment, the actual upstream writer advances by 40-byte header plus 8-byte-aligned payload.)

The owning firmware context must stay unattached during formatting, and the platform must prove buffer ownership, disjointness, valid firmware addresses, and uncached (or equivalently maintained) shared memory.

## Paced, immediate, batched, and paired submission APIs

The module supports four submission modes over the same ring layout, all accepting up to eight command descriptors per sequence (`PVR_CCCB_MAX_COMMANDS`) with 8-byte-aligned payloads and published task (`201..211` with `PVR_CCCB_TASK`) or generic (`212..219`) opcodes. Semantic validation of payloads and GPU addresses belongs to the submitting driver (`pvr_compute_queue.c`, `pvr_job_submit.c`).

- **Paced submission (`pvr_cccb_begin` and `pvr_cccb_poll`).** Copies descriptors into the transport, samples ring space, writes one header or up to 256 payload bytes (`PVR_CCCB_CHUNK_BYTES`) per poll, publishes a barrier, submits one 88-byte KCCB `KICK` (carrying up to three cleanup addresses, `PVR_CCCB_MAX_CLEANUPS`), and settles the KCCB slot once the KCCB read offset passes it (`status == 0`) or firmware writes a return word of `1`. One KICK may be outstanding per ring while the owner continues servicing firmware control and events.
- **Immediate single-ring kick (`pvr_cccb_try_kick`).** Writes a complete command sequence and issues an immediate KCCB `KICK` with optional Hardware Render Target (HWRT) cleanup addresses, matching upstream `pvr_cccb_send_kccb_kick`. Returning `PVR_CCCB_AGAIN` leaves the published write cursor unchanged.
- **Combined render-pair kick (`pvr_cccb_try_kick_pair`).** Stages geometry commands on the geometry ring and partial-render fragment commands on the fragment ring, then emits one combined KCCB kick (`pvr_cccb_send_kccb_combined_kick`) carrying the HWRT cleanup records on the geometry half. Either both rings publish atomically or neither does.
- **Batched compute staging (`pvr_cccb_try_append`, `pvr_cccb_try_publish`, and `pvr_cccb_discard_batch`).** Under one transport lock, appends multiple command sequences into the ring without advancing the visible write cursor so consecutive Vulkan compute command buffers share a single KCCB `KICK` ([Vulkan streams](designs/gpu-vulkan-streams.md)). If the ring fills, earlier appended sequences remain ready to publish. If `pvr_cccb_try_publish` returns `PVR_CCCB_AGAIN` because the KCCB is full, the published cursor stays unchanged and the batch is discarded for retry, whereas `PVR_CCCB_FAULT` retains resources for recovery.

To permit wraparound without issuing a separate padding-only kick, every single sequence's headers and payloads plus one 40-byte padding header must fit in half the ring. When a command would cross the ring boundary, the writer inserts a padding command and resumes at offset `0`.

## Failed operations retain their resources

Every operation is bounded by a monotonic microsecond deadline checked before and after each step, rejecting backward clock readings across both the client ring and the KCCB. Any I/O error (`PVR_CCCB_IO`), corrupt cursor (`PVR_CCCB_CURSOR`), epoch change (`PVR_CCCB_QUEUE`), deadline expiry (`PVR_CCCB_TIMEOUT`), or rejected KCCB return (`PVR_CCCB_COMMAND`) latches `PVR_CCCB_FAILED` and aborts the shared KCCB via `pvr_ccb_abort()`. Because a failed write may have modified shared memory, all descriptors, payloads, tokens, and cleanup records remain owned until independent isolation verifies the GPU is stopped.

## Host verification and references

`checks/pvr-cccb.py` actively tests `drivers/gpu/pvr_cccb.c` against the real KCCB implementation and compiles the pinned upstream `pvr_cccb.c` functions (`linux-orangepi` revision `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`, [pvr_cccb.c](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/gpu/imagination/pvr_cccb.c)) to compare ring writes, wraparound padding, combined kicks, full-KCCB retry with write-cursor wrap, and retained fault handling. Historical baseline check records are also preserved in [gpu-cccb.jsonl](evidence/gpu-cccb.jsonl).

In the standalone freestanding AArch64 Clang 21 build, the earlier single-mode object measured `2,976` bytes of text and read-only data with zero writable static data and a `96`-byte maximum direct frame. On hardware, `pvr_cccb.c` executes in every OS compute, replay, and Vulkan board run ([GPU status](status/gpu.md)).
