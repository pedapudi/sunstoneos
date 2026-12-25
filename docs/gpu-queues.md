# GPU firmware command transport

The native firmware queue transport ([include/pvr_ccb.h](../include/pvr_ccb.h),
[drivers/gpu/pvr_ccb.c](../drivers/gpu/pvr_ccb.c)) implements the two shared
ring buffers that carry control commands and events between the ARM64 CPU and
the PowerVR GPU's internal MIPS firmware processor. It formats both queues,
submits commands, collects firmware return statuses, supports direct no-reply
job submissions on the fast path, and receives firmware events. It runs in the
integrated A733 OS image (`SUNSTONE_A733_OS` with `SUNSTONE_GPU=ON`), where
board runs have executed tens of thousands of compute and graphics submissions,
and in the QEMU and host service models. [GPU status](status/gpu.md),
[firmware initialization records](gpu-fw-state.md),
[FreeRTOS service](gpu-service.md)

In the PowerVR reference driver, the host-to-firmware command ring is called
the Kernel Command Control Buffer (KCCB), and the firmware-to-host event ring
is called the Firmware Command Control Buffer (FWCCB).

## Shared regions match the pinned firmware ABI

The protocol matches the pinned board driver's `pvr_ccb.c`, `pvr_fw.c`, and
firmware Application Binary Interface (ABI) headers, preserving their
[MIT notice](../drivers/gpu/LICENSE.pvr). Five uncached shared-memory regions
make up the transport.

| Region | Bytes | Ownership |
| --- | ---: | --- |
| `PVR_CCB_HOST_CONTROL` | 144 | Host writes producer index; firmware writes consumer index |
| `PVR_CCB_HOST_COMMANDS` | 11,264 | 128 slots of 88 bytes; host publishes commands |
| `PVR_CCB_RETURNS` | 512 | 128 4-byte status words; host zeroes a slot before submit and firmware writes status |
| `PVR_CCB_FIRMWARE_CONTROL` | 144 | Firmware writes producer index; host writes consumer index |
| `PVR_CCB_FIRMWARE_COMMANDS` | 2,816 | 32 slots of 88 bytes; firmware publishes events |

Each control block places the 32-bit write offset at byte 0 and the 32-bit read
offset at byte 128 (separate cache lines). The wrap mask (127 for KCCB, 31 for
FWCCB) sits at byte 132, and the fixed command size (88 bytes) sits at byte 136.
One slot always stays empty so the producer and consumer can distinguish a full
ring from an empty ring. Control allocations require 16-byte base alignment,
and all 4-byte cursor and return accesses must be aligned atomic words. The
[MIPS preparation interface](gpu-mips.md) maps these five regions into the
firmware address space.

The transport accepts already admitted, trusted 88-byte commands. It verifies
that the first 32-bit word contains the `0x2abc0000` (`PVR_CCB_MAGIC`) header
tag and a nonzero command ID, while payload semantics, firmware pointers,
resource lifetimes, and caller permissions remain the responsibility of the
command producer and the GPU service.

## Publication and result ownership are separate

`pvr_ccb_submit` copies the 88-byte command into the next KCCB slot, zeroes its
4-byte return status word, executes a release barrier, advances the shared host
write offset, executes another release barrier, and rings the Meta/MIPS Task
Scheduler (MTS) doorbell register (`0x0b00`, value `0`) followed by a device
completion barrier. Only after the doorbell write completes does it return a
`struct pvr_ccb_token` containing the queue epoch, a monotonically increasing
serial number, and the slot index.

Each call to `pvr_ccb_init` requires a distinct nonzero epoch. A KCCB slot
remains reserved until the caller frees it via `pvr_ccb_collect` or
`pvr_ccb_settle`, even if firmware has already advanced its read offset past
that slot. Holding the reservation prevents a new submission from overwriting
an uncollected return word. Stale or duplicate tokens are refused.

The firmware's command-executed bit (`bit 0` of the return word) confirms only
that the MIPS firmware processed the control command. It does not confirm that
a GPU shader or render job has finished executing. Cleanup-busy (`bit 1`) and
poll-failure (`bit 2`) bits are returned to the caller intact. Because the open
A733 firmware does not write a return word for the startup health-check command,
`pvr_ccb_settle` allows a caller that verified execution through the firmware's
executed-command counter to release a slot once `pvr_ccb_poll` sees the
firmware read offset advance past it.

For high-rate compute job kicks, `pvr_ccb_submit_noreply` submits a command
without holding a return-slot reservation. When the native backend has admitted
a direct uncached view (`struct pvr_ccb_direct`) at `READY`, `submit_direct`
copies the 8-byte-aligned command straight to the Normal Non-Cacheable ring,
zeroes the return word, orders the write-offset store with `DMB OSHST`,
completes it with `DSB SY`, and rings the direct MTS doorbell callback. The
producer tracks job completion through its own GPU timeline fence and hang
deadline.

`pvr_ccb_receive` copies one 88-byte FWCCB event into `q->last_event` before
advancing the firmware-event read offset, then copies it to the caller. Each
call consumes at most one event. `REQUEST_GPU_RESTART` (ID 109) and firmware
page-fault (ID 112) events latch `PVR_CCB_FAILED` and return `PVR_CCB_RESTART`
with the event payload intact. Other valid events return `PVR_CCB_OK` for
service dispatch.

## Deadlines and failures retain ownership for recovery

The transport never sleeps or retries internally. If the ring is full or the
next slot still holds an uncollected return reservation, submission returns
`PVR_CCB_AGAIN` immediately. An expired submission deadline returns
`PVR_CCB_EXPIRED` without publishing anything. `pvr_ccb_poll` scans at most
128 pending return slots and latches `PVR_CCB_FAILED` if any pending slot's
deadline expires.

Corrupt control metadata, impossible firmware cursor movement, unsupported
return bits (any bit outside `0x7`), or any failed memory, barrier, or doorbell
callback latches `PVR_CCB_FAILED` and clears the direct view. After failure,
all further device I/O is refused, while return statuses already recorded in
`q->slots` remain collectible without hardware access. Because a failed write
may still have reached device-visible RAM, failure never authorizes replaying
the command or freeing shared buffers.

`pvr_ccb_abort` stops further I/O after an external service fault while
preserving recorded results. `pvr_ccb_retire` closes a `PREPARED` or `ACTIVE`
queue cleanly during shutdown after firmware handshakes finish. Reinitializing
a queue that is not in `PVR_CCB_NEW` is refused. Only after an independently
verified hardware stop may the platform zero the `struct pvr_ccb` state and
initialize it again with a fresh epoch. All calls must be serialized by one
privileged worker task or transport lock.

## Verification scope

Board runs on ports 3-1 and 3-3 exercise both the callback-based control path
(`pvr_ccb_submit`, `pvr_ccb_settle`, `pvr_ccb_receive`, `pvr_ccb_retire`) and
the direct fast path (`pvr_ccb_submit_noreply`) across compute, graphics,
timeout recovery (`pvr_ccb_abort`), and reopen cycles. See
[GPU status](status/gpu.md).

`checks/gpu-fast-invariants.py` and the QEMU `gpu-service-model` target link
`pvr_ccb.c`. `checks/event-gpu.py` checks worker waits and client wakeups.
Historical standalone unit-check results covering ring wrap, callback fault
injection, and ABI byte comparison are recorded in
[evidence/gpu-queues.jsonl](evidence/gpu-queues.jsonl). Those standalone checks
were removed from the active suite.
