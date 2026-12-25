# Which wakeups can SunstoneOS avoid?

24 December 2026 · The [host checks](../../checks) exercise the native
wait paths. The comparison uses `71fcb68b9` as the baseline. These checks
do not measure board power or delivered interrupts.

A task wakes when it leaves a blocked state. Several notifications can
coalesce into one wake. A pending flag can skip a sleep. A yield can leave
a task runnable. A single interrupt can release several tasks.
The rates below describe individual waits. Adding them can overcount CPU
wakeups. This review adds no board measurements or energy estimates.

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

## Workload-dependent opportunities

| Path | Extra work | Smallest change and decisive check |
| --- | --- | --- |
| [UART](../../apps/os/serial.c) 202–231 and [stream](../../drivers/uart/a733_uart_stream.c) 5–31 | RX signals once before draining and again afterwards. A reader on another core can run before any byte is visible. The two notifications can coalesce. | Compare a first-byte publication with the existing early signal. Keep the final wake for late bytes, errors and TX. Require unchanged receive latency and no lost bytes before adopting it. |
| [RS-485](../../apps/os/serial.c) 668–676 | After FIFO empty, each unsuccessful transmitter-idle check costs a call to the owner and a 20 µs sleep. | Use the configured character time and actual FIFO state to reduce premature queries where possible. Verify final stop bit, direction change and turnaround. Only the transmitter-empty flag proves idle. |
| [Scheduler](../../kernel/scheduler/freertos.c) 1357–1368, 4609–4614, 4697–4717 | A higher priority loan can send both a [control hint](../../kernel/scheduler/freertos_control.c) and an [owner publication](../../kernel/scheduler/owner.c). A task notification can follow. | Count delivered interrupts separately from sends on a remote call. Combine signals only if priority masking, migration, suspension and release still work. There is no fixed interrupt count per call. |

The public wait sets deliberately cover all ports or pins in a selected
class. An event on a different port is a class change. Keep this simple
unless a workload shows repeated useless resumes. Check whether SD and
file completions leave direct task hints when main observes the result
before registering. Preserve wakeups that shorten an active write deadline.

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
counted 11–13 timer interrupts per quiet 100 ms. It cannot attribute those
interrupts to today's tasks. Idle work requests already coalesce. The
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
callers and build selections. It did not instrument physical cores, inspect
external firmware, audit every fetched library or cover every application
and protocol state. The two host experiments isolate the specific behaviors
above. Board-wide wake counts and power savings remain unmeasured.
