# Native NPU controller core

The Neural Processing Unit (NPU) controller core is implemented, host-checked
inside [`checks/npu-memory.py`](../checks/npu-memory.py), and linked into the
integrated OS image ([`cmake/sunstone-os-core.cmake`](../cmake/sunstone-os-core.cmake))
that runs on both boards ([NPU status](status/npu.md)). Startup, command
submission, interrupt-driven completion, injected Memory Management Unit (MMU)
fault recovery, local close, and restart are demonstrated on hardware.

The [interface](../include/a733_npu_controller.h) exposes `a733_npu_open`,
`a733_npu_submit`, `a733_npu_submit_bounded`, `a733_npu_poll`,
`a733_npu_advance`, `a733_npu_check_timeout`, `a733_npu_recover`,
`a733_npu_cancel`, `a733_npu_reap`, `a733_npu_close`, and `a733_npu_bootstrap`.
The [implementation](../drivers/npu/a733_npu_controller.c) adapts the pinned
VIPLite 2 register sequences recorded in [npu.md](npu.md), preserves their MIT
license notice, and wraps them in a native single-owner state machine that
enforces deadlines and resource retention.

Startup and cancellation follow `vip_drv_hardware.c`, bootstrap command
encoding follows `vipdrv_device_prepare_initcmd` in `vip_drv_device.c`, and
event acknowledgment follows `os/linux/vip_drv_device_driver.c`.

## Platform and memory requirements

The [FreeRTOS service](npu-service.md) serializes every controller call on one
privileged Exception Level 1 (EL1) worker task. The
[native adapter](npu-native.md) and OS runtime provide register, monotonic
time, delay, barrier, and memory-publication callbacks. Before calling
`a733_npu_open`, the [startup sequencer](npu-startup.md) powers domain 4, locks
`PLL_NPU`, routes shared Static RAM (SRAM) to the NPU, releases local resets,
and opens the register window. Because a synchronous bus stall can block any
software timeout, the board runs under an independent hardware watchdog.

Reading event register `+0x10` acknowledges and clears hardware events, so only
the serialized controller worker reads `+0x10`. Under interrupt-driven operation,
the GIC interrupt handler masks IRQ 97 and notifies the worker without touching
`+0x10`.

The `publish` callback validates the selected [MMU image](npu-mmu.md) and
command buffer and performs cache maintenance before the controller triggers
hardware. The `finish` callback invalidates device-written buffers after full
bus idle. Both callbacks return `1` on success, `0` for a memory fault
(`A733_NPU_MEMORY`), or `-1` if a job cycle-counter read fails
(`A733_NPU_COUNTER`).

`a733_npu_open` borrows the MMU image, bootstrap buffer, and resource bundle
until `a733_npu_close` succeeds. `a733_npu_submit` and
`a733_npu_submit_bounded` borrow the submitted command's buffers until
`a733_npu_reap` succeeds. Any fault retains all borrowed resources.

## Startup, submission, and completion

`a733_npu_open` accepts a controller in `A733_NPU_COLD` or `A733_NPU_CLOSED`
(enabling local close and reopen). It checks chip product ID `0x1000003b`
(`+0x30`) and revision `0x9202` (`+0x24`), publishes the bootstrap allocation
and page tables, executes the reference driver's two soft-reset passes, and
programs memory counters, clock-gating controls, page-directory MMU mode
(`+0x3b4` = `pd_entry`, `+0x388` = `0x21`), reorder controls, and event mask
(`+0x14` = `0xc0000001`). After draining reset-era event status and waiting
10 µs, `ready_to_start` verifies the programmed MMU and interrupt registers,
full idle (`0x7fffffff` at `+0x04`), and clear event status (`+0x10` = `0`),
then triggers the bootstrap command stream.

`a733_npu_bootstrap` writes 208 bytes (`A733_NPU_BOOTSTRAP_BYTES`) containing
an MMU TLB flush, reference initialization states, internal SRAM base
`0x400000` (state `0x0e4e`), zero AXI SRAM base and end (`0x0e4f`, `0x0e50`),
pixel-engine completion event 0, `END`, and a second `END` padding pair.

To start a command, `trigger` writes the 64-byte-aligned device command address
to `+0x654`, issues a full barrier, and writes
`a733_npu_fetch_word(readable_bytes)` to `+0x3a4`. The fetch word encodes
`0x10000 | (min(readable_bytes, 524280) >> 3)`, where `524,280` bytes
(`A733_NPU_FETCH_BYTES`) is the 16-bit hardware fetch-count ceiling and
`4,096` bytes (`A733_NPU_MIN_COMMAND_BYTES`) is the minimum command allocation
size. Command streams must be 8-byte-aligned in length, fit within 32-bit
device virtual memory, avoid the `0x400000`–`0x47ffff` SRAM window, and end
with pixel-engine event 0 followed by `END`.

`a733_npu_submit_bounded` additionally accepts a reference timestamp
`sampled_us` and an optional `cutoff_us`. If the cutoff has already elapsed, it
returns `-1` before borrowing the command. Otherwise it clamps the job timeout
to the remaining cutoff window.

During execution, `a733_npu_advance` checks the active deadline, optionally
reads `+0x10`, and accumulates observed event bits into `c->irq_seen`. Event
bit 30 (`EVENT_MMU`, `0x40000000`) triggers `mmu_capture` to read MMU status
(`+0x384`) and the faulting device address (`+0x380`), updating volatile
`mmu_stage` (`1` event seen, `2` reading status, `4` reading address, `5` both
read) so a stalled register read stays diagnosable, then enters
`A733_NPU_FAULT` with `A733_NPU_MMU`. Any other nonzero event bit besides
completion bit 0 faults with `A733_NPU_IRQ`.

Normal completion requires event bit 0 and full idle (`0x7fffffff` at `+0x04`).
The controller reads `+0x10` once per completion, matching the vendor handler,
then runs a barrier and invokes `ops.finish`. For bootstrap, it waits 10 µs and
enters `A733_NPU_READY`. For an application job, it enters `A733_NPU_DONE`
until `a733_npu_reap` returns the token and restores `A733_NPU_READY`.

## Cancellation, MMU recovery, and close

`a733_npu_cancel` requires `A733_NPU_RUNNING` or `A733_NPU_BOOTING` and a
timeout greater than 100 µs. It sets bit 3 at `+0x3a8`, records
`cancel_asserted_us`, and enters `A733_NPU_CANCEL_ASSERTED`. Once more than
100 µs have elapsed, `a733_npu_advance` clears bit 3 and enters
`A733_NPU_CANCEL_WAIT`, polling `+0x3a8` bit 4 (cancellation acknowledgment)
and full idle (`0x7fffffff`). After full idle, it drains `+0x10` once to catch
any late MMU or IRQ error, runs `ops.finish`, and enters `A733_NPU_CANCELED`.
`a733_npu_reap` moves a canceled controller to `A733_NPU_DRAINED`, which
permits `a733_npu_close` and refuses new submissions until reopen.

`a733_npu_recover` implements vendor recovery after an application-job
`A733_NPU_MMU` fault. It executes the `vipdrv_hw_cancel` handshake (assert bit
3 at `+0x3a8` for 100 µs, clear it, and poll bit 4 up to 200 times at 100 µs
intervals, reporting whether acknowledgment arrived in `*cancel_seen`), then
re-runs `a733_npu_open` to perform the two reset passes, reprogram the MMU, and
trigger a fresh bootstrap stream. On board tests, injected descriptor and
command MMU faults recover in about 32 ms and leave the controller usable for
subsequent jobs ([NPU status](status/npu.md)).

`a733_npu_close` requires `A733_NPU_READY` or `A733_NPU_DRAINED`. It verifies
the MMU and interrupt registers (`+0x3b4`, `+0x388`, `+0x14`), full idle, and
clear `+0x10`, disables interrupt mask `+0x14` and MMU control `+0x388` with
readback, issues a barrier, checks full idle again, and enters
`A733_NPU_CLOSED`.

All non-MMU faults (`A733_NPU_IO`, `A733_NPU_IDENTITY`, `A733_NPU_NOT_IDLE`,
`A733_NPU_REGISTER`, `A733_NPU_IRQ`, `A733_NPU_TIMEOUT`, `A733_NPU_MEMORY`,
`A733_NPU_COUNTER`) are terminal for the controller instance and retain all
borrowed resources. Timeouts use unsigned modulo-`2^64` microsecond arithmetic
with durations from `1` through `INT64_MAX`.

## Optional notified progress

`a733_npu_advance(c, sample_events)` separates destructive event reads from
deadline and state progress. In the interrupt-driven service, the worker passes
`sample_events = 1` only after IRQ 97 is masked and its notification arrives,
and passes `sample_events = 0` when checking deadlines or waiting for full idle
after event 0 is latched. If `sample_events = 1` observes a nonzero `+0x10`
while the controller is idle between jobs, it faults with `A733_NPU_IRQ` so an
unexpected event is never credited to a later job.

`a733_npu_check_timeout` checks only elapsed time without touching MMIO or
cache callbacks, allowing deadline enforcement while interrupt masking is
deferred. `a733_npu_poll` preserves simple polled behavior by returning
immediately when inactive and calling `a733_npu_advance(c, 1)` when active.

## Focused validation

[`checks/npu-memory.py`](../checks/npu-memory.py) tests `a733_npu_controller.c`
together with `a733_npu_memory.c` and `a733_npu_mmu.c` under AddressSanitizer
and UndefinedBehaviorSanitizer. Service-level tests in
[`checks/os-npu-service.py`](../checks/os-npu-service.py) and
[`checks/event-npu.py`](../checks/event-npu.py) exercise interrupt completion,
cancellation, MMU fault recovery, and timeout retention. Earlier standalone
controller evidence is recorded in
[npu-controller.jsonl](evidence/npu-controller.jsonl).

Compile the standalone AArch64 object target after configuring a build as
described in [build.md](build.md).

```sh
cmake --build "$HOME/.cache/sunstoneos/build/qemu-virt" --target a733-npu-controller
```

[Earlier build fingerprints](https://github.com/pedapudi/sunstoneos/blob/7bd3ae1502b776485888e421ce587101cc46583e/docs/npu-controller.md#L144-L149)
