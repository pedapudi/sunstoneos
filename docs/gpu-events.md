# GPU firmware events resolve owned resources before dispatch

The firmware event decoder and dispatcher
([include/pvr_gpu_events.h](../include/pvr_gpu_events.h),
[drivers/gpu/pvr_gpu_events.c](../drivers/gpu/pvr_gpu_events.c)) parses the
eight 88-byte event types delivered through the Firmware Command Control Buffer
(FWCCB) and resolves their firmware resource IDs against an epoch-scoped
ownership catalogue before calling a registered handler.

The dispatcher itself does not allocate depth/stencil buffers, grow free lists,
or send firmware reply commands. Those actions belong to the service that
registers the handlers. In the integrated OS image (`SUNSTONE_A733_OS`), the
[GPU lifecycle service](gpu-service.md) runs `pvr_gpu_events` for statistics
updates (`PVR_GPU_EVENT_STATS`, ID 107), registering one process resource with
ID `0` for all contexts in the current service session and applying each
signed adjustment to one of six per-session counters in `s->statistics`. An
update naming another process ID or overflowing a 64-bit signed counter fails
the service. The context PID at byte 144 identifies that accounting
process. The allocator tracks memory ownership separately. Separate handlers in `platform/a733/gpu_render.c` and
`drivers/gpu/pvr_compute_queue.c` handle free-list growth (ID 103) and context
resets (ID 105) directly when render or compute contexts are active.

## Decoding follows the fixed firmware ABI

`pvr_gpu_event_decode` accepts an exact 88-byte buffer at any byte alignment,
reads fields explicitly in little-endian order, and modifies its output struct
only after full validation. Word 0 holds the command magic (`0x2abc0000`) ORed
with the event ID (101 through 108), word 1 holds compatibility flags, and the
type-specific payload begins at byte 8.

| Event ID | Enum constant | Decoded request or notification | Resources resolved |
| --- | --- | --- | --- |
| 101 | `PVR_GPU_EVENT_BACK` | Back a depth/stencil buffer with physical memory | One depth/stencil buffer (`PVR_GPU_RESOURCE_ZS`) |
| 102 | `PVR_GPU_EVENT_UNBACK` | Remove a depth/stencil buffer's backing | One depth/stencil buffer (`PVR_GPU_RESOURCE_ZS`) |
| 103 | `PVR_GPU_EVENT_GROW` | Grow a GPU parameter free list | One free list (`PVR_GPU_RESOURCE_FREELIST`) |
| 104 | `PVR_GPU_EVENT_RECONSTRUCT` | Reconstruct free lists after recovery | Every requested free list, in order |
| 105 | `PVR_GPU_EVENT_RESET` | Report a context reset, reason, engine, job, and fault info | One context, or every registered context when `PVR_GPU_RESET_ALL_CONTEXTS` (flag bit 1) is set |
| 106 | `PVR_GPU_EVENT_DEBUG` | Request a debug dump | None (device-wide) |
| 107 | `PVR_GPU_EVENT_STATS` | Adjust one of six render/compute statistics for an accounting ID | One accounting owner (`PVR_GPU_RESOURCE_PROCESS`) |
| 108 | `PVR_GPU_EVENT_CLOCK` | Notify the host of a core clock rate | None (device-wide) |

The decoder enforces the pinned Application Binary Interface (ABI) bounds.
Reset reasons must fall in `0..5` or `12..16`, engine numbers must be at most
`8`, reset flags may use only bits 0 and 1, statistic selectors must be in
`1..6`, and a reconstruction request may list at most 18 IDs
(`PVR_GPU_EVENTS_RECONSTRUCT`). Reset page-catalogue and fault addresses are
copied as plain diagnostic integers and are never dereferenced. The handler
checks bit 0 of the reset flags to decide whether the fault address is valid.

Padding bytes and inactive union members are ignored. Outer compatibility
flags are preserved verbatim because the pinned ABI defines no valid-bit mask
for that field. Zero resource IDs, empty or duplicate reconstruction lists,
and a zero clock notification remain valid decoded payloads whose semantics
are decided by the registered handler.

The binary layouts match the pinned board driver's
[firmware ABI](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/gpu/imagination/pvr_rogue_fwif.h)
and retain its [MIT license notice](../drivers/gpu/LICENSE.pvr).

## One epoch owns an immutable resource catalogue

`pvr_gpu_events_init` copies up to 64 resource bindings
(`PVR_GPU_EVENTS_RESOURCES`) into `struct pvr_gpu_events` for one queue epoch.
Each binding maps a `(kind, id)` pair to a nonzero platform `owner` and
`token`. Different resource kinds may share the same numeric ID, while
duplicate `(kind, id)` pairs are refused. On refusal, `init` leaves the
destination struct untouched.

The platform must pin every backing object for the duration of the epoch.
Catalogue entries cannot be replaced or reused within that epoch, and tokens
are platform identities instead of firmware addresses.

Every call to `pvr_gpu_events_dispatch` supplies the active queue epoch. The
dispatcher resolves every requested resource ID before invoking the handler.
If the final ID in a multi-ID reconstruction request is unknown, no handler
runs for the earlier IDs. When `PVR_GPU_RESET_ALL_CONTEXTS` is set on a reset
event, the dispatcher resolves every registered `PVR_GPU_RESOURCE_CONTEXT`
entry and ignores the individual `context` field.

The single privileged GPU service worker serializes dispatch. Inside a handler
callback, the `targets` pointer array is valid only for that call, and a later
dispatch overwrites `last_event`. Any handler that defers work must copy the
event and resolved target identities into its own storage before returning. A
handler may return `1` only after completing the requested action or safely
retaining it in an implemented resource service. Handlers must stay bounded
and must never call back into the queue, control worker, or event dispatcher.

The reference driver's
[free-list handlers](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/gpu/imagination/pvr_free_list.c)
define the full allocation response protocol. On SunstoneOS, free-list growth
and reset routing have host model coverage in the Vulkan service
([docs/designs/gpu-vulkan-on-board.md](designs/gpu-vulkan-on-board.md)) and
still need physical board verification under memory pressure.

## Failures preserve diagnostics and ownership

Invalid pointers, overlapping input storage, stale epochs, decode errors,
missing resource ownership, `NULL` (unsupported) handlers, handler failures,
and re-entrant dispatch all latch `PVR_GPU_EVENTS_FAILED` and record the error
code in `s->error`. Subsequent calls return `0` without calling any handler.
Because a failing handler may have modified external state, there is no
automatic rollback or resource reclamation.

When input memory is valid and disjoint from `struct pvr_gpu_events`, dispatch
copies up to 88 bytes into `last_raw` and saves the original byte count in
`last_bytes` before checking the epoch or decoding. After a decode or epoch
error, `last_raw` is the authoritative diagnostic record while `last_event` may
still hold an earlier event. Only after independently verified GPU isolation
may the platform discard the catalogue and reinitialize for a new epoch.

## Verification scope

In the integrated OS image, `pvr_gpu_events` is active in every GPU boot for
`UPDATE_STATS` events and is exercised in the QEMU `gpu-service-model` fixture
(seven statistics updates, including a negative adjustment). Historical
standalone host checks covering all eight event types, nonzero padding,
unaligned inputs, all-contexts resets, recursive dispatch refusal, and nineteen
malformed events are recorded in
[evidence/gpu-events.jsonl](evidence/gpu-events.jsonl). Those standalone checks
were removed from the active host suite. Physical board coverage of free-list
growth, reconstruction, depth/stencil backing, and reset events under live
graphics load remains open. [GPU status](status/gpu.md)
