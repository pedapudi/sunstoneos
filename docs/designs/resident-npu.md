# Resident NPU ownership and recovery

An application opens the [NPU service](app-abi.md) with `ss_npu_open`.
Its declaration sizes the [memory pool](npu-resources.md) for graphs,
tensors and queue entries. The synchronous service can restart after a
local stop. A resident queue lasts for one session per boot. Pin its
producer to `ss_npu_core()` before opening it.

## Completion and timeout

A queued job has up to one second from hardware start. Its deadline
covers every fetch and the wait for full idle after the completion
interrupt. The [driver](../../drivers/npu/npu_runtime_queue.c) checks
both the event and idle state before completing the fence. If the
interrupt never arrives, the [idle clock owner](npu-idle-power-owner.md)
checks the same deadline.

A timeout fails the queue. The [application ring](../../runtime/npu_app_queue.c)
wakes the producer once on failure. A late interrupt cannot complete the
failed fence or start another job. The driver retains the job and its
buffers because expiry alone cannot establish that DMA stopped.

On success, releasing a receipt frees ring capacity. The CPU may access
tensors only after [acquiring the handle](../../include/sunstone_npu_queue.h)
following the last use of all linked buffers.

## Thermal control and supervision

Passive CPU cooling permits NPU work. Stale readings suspend new dispatches
until all five channels have fresh samples. Persistent staleness or a
critical trip requests a terminal stop. The [queue owner](../../apps/os/npu-queue.c) blocks new work
and waits for the active job within the stop deadline. It returns the
device to the service for local stop only after a successful drain.

Outside shutdown, a contained fault makes the NPU service unavailable
while the OS continues. Loss of interrupt mask control puts the shared
interrupt controller at risk and ends the boot. During shutdown,
[the stop coordinator](../../apps/os/quiesce.c) records the fault.
A retained queue cannot certify a clean stop.

The [supervisor](../../apps/os/services.c) checks the active NPU client
within a five-second window and tracks its blocked waits separately.
After normal close, the suspended client needs no further reports while
its published result and live interrupt and worker state still confirm
a clean stop. A late interrupt invalidates that proof.

## Card boot

The [boot slot](../boot-slots.md) holds the OS image. Applications can
read graph packs and inputs from the card's FAT32 partition. Stage 2
checks [DMA-capable devices](../remote-writers.md) before reading the card.
[NPU startup](../npu-startup.md) checks the SRAM route, resets and PLL
on entry.

[Board results](../status/npu.md) cover resident inference after USB ROM
launch. Card-booted inference and recovery after a watchdog reset during
an active job remain unverified. In particular, the state of the
[shared SRAM route](npu-sram-route.md) at ROM entry after reset is unknown.
