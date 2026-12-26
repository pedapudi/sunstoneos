# Which wakeups can SunstoneOS avoid?

24 December 2026 · The [host checks](../../checks) exercise the native
wait paths. The comparison uses `71fcb68b9` as the baseline. These checks
do not measure board power.

A task wakes when it leaves a blocked state. Several notifications can
coalesce into one wake. A pending flag can skip a sleep. A yield can leave
a task runnable. A single interrupt can release several tasks.
The rates below describe individual waits. Adding them can overcount CPU
wakeups.

## Results from the host models

* **Application waits.** In the [scheduler fixture](../../checks/event-misc-application.c)
  a USB change at 1 ms used to interrupt a private call that completed
  at 2 ms. The main task now resumes once at 2 ms. It keeps the USB hint
  for the next generic or USB wait. A completed synchronous device call
  leaves no hint if the caller has yet to register. USB retirement in
  `ss_finish` explicitly waits for USB, including the last buffer return.
* **HDMI.** The [display model](../../checks/display-service.c) counted
  eight idle fields with zero task notifications, down from eight.
  The interrupt still counts fields. Flips and layer disable wake the
  owner. Returning the audio sampler wakes shutdown even if timing stops.
* **USB console.** A [short reply](../../checks/ssh-console.c) publishes
  its output and status with one signal. A full ring wakes the producer
  on a read. A completed line waits for space or cancellation without
  polling. A running line keeps its own deadline and the two-second
  host silence limit.
* **Wi-Fi.** [Blocking](../../checks/ssh-admission.c) and
  [asynchronous](../../checks/ssh-info.c) status requests use the radio
  notification and a single absolute deadline. Reusing the request
  cannot make a previous caller wait for the next command.
* **Bluetooth Classic.** An [event](../../checks/bt-classic-owner.c)
  wakes the registered worker or falls back to main. The first release
  after a producer blocks wakes the radio. [Disconnect](../../checks/bt-classic-reconnect.c)
  still completes through a full queue. Registration ends when the wait
  returns, so the owner never holds a worker handle past its lifetime.
* **Keyboard.** Reading a [snapshot](../../checks/usb-keyboard-client.c)
  wakes the host only for deferred work. A simultaneous key change or
  detach hands the wake to the reader before it releases the slot.
* **UART.** An untraced [257-byte write](../../checks/serial-service.c)
  takes two FIFO loads and one completion wake. RX, errors, tracing
  and expiry still signal the application.
* **SD startup.** The [opener](../../checks/os-quiesce-storage-wait.c)
  waits for PMIC readiness once with the original time budget.
  A stop or PMIC fault wakes it. A fatal fault elsewhere may have no
  task notification, so the absolute deadline still matters.
* **Priority loans.** The [two-core test](../../checks/scheduler-lend-qemu.c)
  observes the control interrupt without a second band interrupt when
  a blocked owner gains and releases a loan. An event for the same task
  still gets its own publication.
* **Storage.** [File](../../checks/storage-service.c) and
  [SD](../../checks/event-sd.c) requests signal the wait the caller uses.
  A late SD reply preserves the watchdog's deadline record. A shorter
  write deadline can still wake main before the request completes.
* **Serial.** The [service model](../../checks/serial-service.c) consumes
  the first byte at the first wake. A longer burst signals again for the
  remaining bytes. One 115200 baud 8N1 character needs one transmitter
  status query after FIFO empty in the model. Physical RS-485 turnaround
  and untraced receive latency still need measurement.

The public wait sets cover all ports or pins in a selected class. Narrow
the scope only if a workload shows repeated useless resumes.

## Deadlines that have a job

* **Thermal protection.** [Thermal sampling](../../apps/os/thermal.c)
  (173–200, 397, 598–609, 666–685) runs every 25 ms. A separate 125 ms
  record starts with the first usable reading, even before an application
  starts an activity window. Its deadline can wake the task between samples
  until the record freezes. The first interrupt can establish the report
  phase between samples. Keep that [independent deadline](../designs/thermal-owner-events.md)
  so a late sample cannot delay a report or change its origin.
* **Power and supervision.** The [20 ms supervisor](../designs/supervisor-events.md)
  observes faults that have no notification. The [500 ms PMIC cap](../../apps/os/main.c)
  (163–205, 557–558) reports progress within a one-second window. Only remove
  the latter if [supervision](../../apps/os/services.c) can verify a real
  blocked wait, with request and stop notifications. Merely sleeping forever
  would leave supervision without evidence of progress.
* **USB-C.** An empty port can wait for an interrupt. When supplying power,
  the [provider](../../include/a733_typec.h) refreshes every 5 ms and checks
  status over I²C every 50 ms if the pin stays high. The [power task](../../platform/a733/typec_native.c)
  waits until the earlier of two lease expiries. Its actual cadence depends on
  when the provider renews them. [The 10 ms lease](../designs/remaining-owner-waits.md)
  lets the power task cut VBUS even if the provider stalls. Keep that bound.
* **NPU.** [The power task](../../drivers/npu/npu_runtime_queue.c) (136–160,
  310–312, 454–522) checks busy work at 10 ms or sooner for an expiring job.
  It sleeps without a timer once gated. [The current design](../designs/npu-idle-power-owner.md)
  avoids signaling every job. A longer sleep needs a signal when the queue
  drains or a new job expires earlier. Compare total signals and timeouts
  across short jobs and long ones before trading one for the other.
* **Clock changes.** [CPU](../../apps/os/cpu.c) and [GPU](../../drivers/gpu/pvr_gpu_service.c)
  transitions can request 1 ms retries. Signal a completed transition where
  a producer exists. Preserve finite deadlines for hardware that may stall.
  The one-tick fallback loops in [GPU queue](../../drivers/gpu/gpu_queue.c)
  and [NPU service](../../drivers/npu/npu_service.c) are outside the native
  OS build.

## Other paths checked and limits

The [native build](../../cmake/sunstone-os-core.cmake) uses CPU0's one-shot
timer by default. The [older board comparison](../status/latency.md#cpu0-one-shot-timer-wakes)
counted 11–13 timer interrupts per quiet 100 ms. Two [matched quiet intervals](../evidence/thermal-owner-events.jsonl)
on 3-1 had four thermal waits each alongside 11 and 9 CPU0 timer interrupts
(`1798325008263144670-26bd6198` and `1798325296111201636-d261f5a1`).
This fits the 25 ms sample period. A timer interrupt can serve several tasks.
Idle work requests already coalesce. The
[scheduler](../../kernel/scheduler/freertos.c) (971, 3981) retries slot
growth after a tick only during competing allocations.

[USB device](../../apps/os/usb0-wait.h) and [host](../../apps/os/host_irq.c)
have idle interrupt waits. Startup, deferred interrupt rearm and busy batches
can set earlier deadlines. [Radio startup and recovery](../../apps/os/board-radio.c)
(253–264) retry some steps at 50 µs, with separate supply and reset holds.
[Network timers](../../network/net_lwip.c) (261–312) skip inactive work.
Leave USB audio transfers, camera frames, DMA completions, CAN traffic,
radio recovery and network protocol deadlines tied to the requested work.

The [SPI reset](../../apps/os/spi.c) checks at 1 µs intervals during open.
[CAN mode changes](../../drivers/can/mcp2515.c) reread status over SPI while
a transmission may finish. If repeated reads matter, space retries after
the first miss within the existing timeout. [RTC edge measurement](../../apps/os/rtc.c)
is diagnostic. Clock, pin, video, DMA and interrupt-controller setup also
contain short waits for hardware or locks. A requested delay gives no
sustained interrupt rate.

This review followed native service and driver paths, including their
callers and build selections. The [CPU0 diagnostic](../designs/scheduler-latency-measurement.md#real-time-wake-qualification-uses-local-timers)
measures elapsed time in the barrier and wait path separately from scheduler
idle time. See the [scheduler records](../evidence/scheduler.jsonl).
Board-wide wake counts and power savings remain unmeasured.
