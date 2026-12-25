# Which wakeups can SunstoneOS avoid?

24 December 2026 · Native A733 OS at `71fcb68b9`. Start with USB traffic
interrupting unrelated application work. It is reproducible with the host
scheduler. A second model confirms unnecessary HDMI notifications. Other
findings come from tracing the code.

A task wakes when it leaves a blocked state. Several notifications can
coalesce into one wake. A pending flag can skip a sleep. A yield can leave
a task runnable. A single interrupt can release several tasks.
The rates below describe individual waits. Adding them can overcount CPU
wakeups. This review adds no board measurements or energy estimates.

## Changes worth making first

### Keep unrelated USB events out of private waits

[Application waits](../../apps/os/application.c) (285–368) change every
`WAIT_TASK` on the main task into `WAIT_USB`. A [USB publication](../../apps/os/usb-service.c)
such as a key or microphone buffer can wake main while it waits for a
[card job](../../apps/os/storage.c) (795, 879), [CAM1 frame](../../apps/os/camera.c)
(1290) or [I²S period](../../apps/os/audio.c) (1399). The result can still be
missing, so main goes back to sleep. Worker tasks skip this conversion.

The host experiment used the production wait functions and the virtual
clock in [the application event fixture](../../checks/event-misc-application.py).
It published the requested result at 2 ms and varied only the unrelated
USB event in the first two cases.

| Wait | USB event | Times the blocked task resumed |
| --- | --- | --- |
| Main task, private result | None | 2 ms, ready |
| Same request | 1 ms | 1 ms, still waiting, then 2 ms, ready |
| Explicit GPIO and UART set, expires at 2 ms | 1 ms | 2 ms, expired |

Select USB at the public generic and USB waits, and at any internal wait
whose result actually comes from USB. Keep direct task notifications,
shutdown, the hint between a check and registration, and the predicate
check after registration. Preserve the supervisor's record of the actual
sleep. Use the same experiment to require one resume for the private result
and prompt delivery for a USB subscriber. No new event dispatcher is needed.

### Keep counting HDMI fields without waking an idle display task

[The display interrupt](../../apps/os/display.c) (99–105, 807–813) always
notifies the [display task](../../apps/os/device-owner.c) (112–128). With
a static picture at 60 Hz that is 60 notifications per second. If the task
is blocked waiting for a command, it wakes to find an empty queue.

The [display model](../../checks/display-service.c) held the last of six
flips for eight frame periods. The interrupt handler sent
eight notifications for eight vertical blanks with no pending flip or new
submission. The model counts calls to the notification function. It cannot
count CPU wakeups.

Keep acknowledging fields and updating the [public blank count](../../include/sunstone_display_service.h).
Notify the task only while a field can advance a flip, layer disable or
shutdown. Arm before testing the condition and disarm on every exit.
Shutdown also waits for HDMI audio to release the sampler (880–888).
Preserve that wake, or signal release directly. In the model, require zero
idle notifications with the same count, then verify a flip and shutdown
while audio releases the sampler. Keep the timeout if fields stop arriving.

### Let the console sleep when only the host can make progress

[USB console](../../apps/os/console.c) (75–134, 153–195) has two distinct
cases. Neither runs continuously on a quiet console.

* A command has ended, but some output still cannot fit in the ring. The
  task wakes once a second indefinitely if the host stops reading and no
  cancel arrives. The host timeout applies only while the command runs.
  Once it ends, wait for space or cancellation. Retain the command deadline
  and the two-second host timeout while a command runs.
* Reading buffered bytes after `FINISHED` still notifies the producer. If
  asleep, it wakes, sees no work and blocks. Skip that signal when the
  reader has observed `FINISHED`. Keep it for a live producer that may be
  waiting for space.

Hold a completed command behind a full ring past one second, then drain it.
Check the wait count, complete output, exit status and immediate next command.

### Use the completion already sent for SSH Wi-Fi status

[SSH settings](../../apps/os/ssh-wifi-settings.c) (139) gives a status
request 300 ms. [The blocking probe](../../apps/os/wifi-probe.c) (32–36)
checks every 10 ms, although [the radio owner](../../apps/os/board-radio.c)
(1105–1115) publishes completion and notifies the caller. That permits
about 30 timeout returns for a stalled request. There is no periodic cost
between commands. The [USB status command](../../apps/os/ssh-info.c)
already uses the asynchronous path.

Wait on the notification for the remaining budget and recheck on unrelated
notifications. Keep the absolute deadline and the shared call's lifetime
across concurrent requests and close. Delay a reply past 10 ms and check
that only the reply wakes the caller. A missing reply must still time out.

## Workload-dependent opportunities

Start with Bluetooth Classic on devices that stream audio to a worker.
The other cases depend on which peripherals or features are active.

| Path | Extra work | Smallest change and decisive check |
| --- | --- | --- |
| [Bluetooth Classic](../../apps/os/bluetooth-classic.c) 318–325, 1212–1216, 1831–1869 | Every event targets main even when a worker is the registered consumer. Every release signals the radio, including releases when space was already available. | Use the registered consumer where present. Preserve main's fallback and lifecycle notifications. Signal space to a blocked producer with a recheck as [BLE](../../apps/os/bluetooth.c) does. Exercise a worker draining a full ring through disconnect. |
| [Keyboard snapshots](../../apps/os/client.c) 397–420, 456–464, 515–517 | Each successful `ss_key_report` read signals the host task even if there is no later snapshot. An empty read sends nothing. | Only signal if the producer deferred work. Keep pending state with the producer and use a race-safe handoff. Test a second report and detach during the read. No current in-tree app calls this API. |
| [UART](../../apps/os/serial.c) 202–231 and [stream](../../drivers/uart/a733_uart_stream.c) 5–31 | RX signals once before draining and again afterwards. A reader on another core can run before any byte is visible. The two notifications can coalesce. | Compare a first-byte publication with the existing early signal. Keep the final wake for late bytes, errors and TX. Require unchanged receive latency and no lost bytes before adopting it. |
| [RS-485](../../apps/os/serial.c) 668–676 | After FIFO empty, each unsuccessful transmitter-idle check costs a call to the owner and a 20 µs sleep. | Use the configured character time and actual FIFO state to reduce premature queries where possible. Verify final stop bit, direction change and turnaround. Only the transmitter-empty flag proves idle. |
| [SD open](../../apps/os/large_sd.c) 556–559 | The opener polls PMIC readiness at 1 ms intervals if it gets there first. [The weak hook](../../apps/os/main.c) has no subscriber. | Signal once on readiness to a registered opener, then recheck. Cover readiness just before registration and keep failure and open deadlines. Leave card command waits alone. |
| [Scheduler](../../kernel/scheduler/freertos.c) 1357–1368, 4609–4614, 4697–4717 | A higher priority loan can send both a [control hint](../../kernel/scheduler/freertos_control.c) and an [owner publication](../../kernel/scheduler/owner.c). A task notification can follow. | Count delivered interrupts separately from sends on a remote call. Combine signals only if priority masking, migration, suspension and release still work. There is no fixed interrupt count per call. |

The public wait sets deliberately cover all ports or pins in a selected
class. An event on a different port is a class change. Keep this simple
unless a workload shows repeated useless resumes. A USB hint saved while
main has no registered wait can also skip the next sleep. Clearing it
indiscriminately loses events between a check and the wait.

## Deadlines that have a job

* **Thermal protection.** [Thermal sampling](../../apps/os/thermal.c)
  (173–200, 397, 598–609, 666–685) runs every 25 ms. A separate 125 ms
  record starts with the first usable reading, even before an application
  starts an activity window. Its deadline can wake the task between samples
  until the record freezes. Align the record with every fifth sample where
  possible. Check timestamps, missed samples and immediate critical records.
  Keep alarm handling, sensor freshness and the sampling interval intact.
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
