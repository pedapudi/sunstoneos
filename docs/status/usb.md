# USB device, host and Type-C

The A733 OS implements a USB0 device console and application channel on
TYPEC16, and a USB 2.0 host on TYPEC24. The host has board results for one
keyboard, one webcam and one serial device. The port labels `3-1` and `3-3`
identify the bench host's USB connection to each board's TYPEC16. The
peripherals in the host tests attach to the board's TYPEC24. See the
[board wiring](../board-wiring.md) and [USB0 service](../usb.md).

## Capabilities

| Operation | Board evidence and scope | Record |
| --- | --- | --- |
| [USB microphone](../../include/sunstone_usb_mic.h) | Select one of up to two UAC1 functions by attachment for mono signed 16-bit input. Borrowed PCM periods carry a starting frame index and the last USB capture callback time. Host models cover loss, drain, restart and unplug with a period held. One isochronous stream. A stopped mic retains the endpoint until detach. Physical input and coexistence with a webcam remain open. | [Host](../../checks/usb-generic-host.c) and [application](../../checks/app-usb-service.c) |
| [USB Ethernet](../../drivers/usb/host/ecm.h) | [Applications](../../include/sunstone_tcp.h) can select one CDC ECM adapter for the image. The USB owner runs the socket queue and requests a fresh DHCP lease on return of the same MAC address. Host models cover USB transfers and socket startup separately. Physical DHCP and a fresh SSH command after reattachment remain untested. | [Ring check](../../checks/usb-host-classes.c), [socket startup](../../checks/board-radio.c) |
| [USB CAN](../can.md) | Host models cover concurrent adapters and channels with independent echoes and close, write expiry before USB submission, classic CAN, 64-byte CAN FD with bit rate switching, receive overflow followed by an idle bus, shutdown during a transfer error and four SLCAN adapters. Physical CAN remains open. | [Host checks](../../checks/usb-host-classes.c) |
| TYPEC16 USB0 device | Port 3-3 completed a 40-byte exchange and returned to responsive FEL with the inherited-ROM takeover mode. The current OS uses the block-reset startup and interrupt-driven service. | [Takeover](../evidence/usb-session-takeover.jsonl) (`usb-session-takeover-r9-v3`), [USB0 platform](../usb-platform.md) |
| TYPEC24 source switch and idle return | Port 3-1 with the connector empty passed a source-disabled control, a one-second pulse and a ten-second hold. VBUS rose within 6.8 ms and fell within 2.0 ms. In a separate one-second idle sample the Type-C task woke once, the power and host tasks did not wake, and the registered return completed with xHCI still stopped. | [USB evidence](../evidence/usb.jsonl) (`1793571557988499335-8426c3ed`, `1796755470812831084-aaa770a3`) |
| Full-speed CDC-ACM and xHCI interrupt completion | Port 3-3 with an ESP32-S3 on TYPEC24 exchanged eight ROM SYNC replies before and after a peripheral watchdog reset, then returned. Paired timing runs measured 32 writes and 256 receive acquisitions. At 40 µs xHCI interrupt moderation, receive gaps were 473 µs median and 1,943 µs p95. Write completions were 564 µs median and 2,037 µs p95. | [USB evidence](../evidence/usb.jsonl) (`1796806484924109101-9476a4b9`, `1796969311680322318-d299754f`, `1796969423102935228-ba12d102`), [timing method](../usb-serial.md#serial-completion-timing) |
| USB 2.0 UVC enumeration and streaming | Port 3-1 with a webcam on TYPEC24 captured 640 × 480 YUYV frames of 614,400 bytes in 230 isochronous slices. The camera listed 34 modes. Continuous MJPEG at 1920 × 1080 and 30 frames/s passed with 1 ms interrupt moderation. Sampled frames decoded. | [USB evidence](../evidence/usb.jsonl) (`1797263931740738906-f156f33a`, `1797266169341284703-50787437`, `1797271593800000911-953551d7`) |
| UVC disconnect and reattachment | Six returning runs on 3-1 resumed 1920 × 1080 MJPEG after an unplug and replug during streaming. Each reported 60 frames after reattachment, with sequence numbers restarting at 1 and zero slice mismatches or refused releases. The absent interval includes the manual unplug time. | [USB evidence](../evidence/usb.jsonl) (`1797789738527875870-cdafeb12` and the other webcam hotplug entries) |
| Boot keyboard events | Port 3-1 with the keyboard already attached to TYPEC24 delivered 17 press and release events in order, with zero dropped events, in a returning run. | [USB evidence](../evidence/usb.jsonl) (`1797791610197313000-702ae108`) |
| USB2 hub, serial and keyboard | The bus-powered hub on 3-1 reports self power. The keyboard mounted on port 3. The XIAO ESP32-S3 on port 2 requested 500 mA, above the socket allowance of 100 mA. | [USB evidence](../evidence/usb.jsonl) (`1798134272844583557-93cb1cdb`) |

## Host and Type-C

The first class call starts the Type-C, GPIO power and xHCI owners. The
selected [OS configuration](../../apps/os/main.c) uses the independent USB2 PHY
and INTID 187. The FUSB302 classifies the attachment and the GPIO owner
controls the PL8/SY6280 VBUS switch under independent progress and
attachment leases. The default is 500 mA. Only the host model has exercised
the optional 5 V, 1.2 A PD offer. The 3-1 hub `17ef:103a` shares the upstream budget
with its downstream devices. Its USB self-power report disagrees with the
physical connection. The [inventory run](../evidence/usb.jsonl)
`1798134272844583557-93cb1cdb` verified source off on return. It did
not measure the current drawn by the hub or its devices.
The [host model](../../checks/usb-host-classes.c) also covers a USB2
keyboard that disconnects and reconnects before the hub reports port
status. The host retires the old device and receives input from the new
one. This sequence still needs a physical check.
The USB2 profile accepts an ordinary sink, a sink with a cable termination
(Rd/Ra) and the Rd/Rd pattern exercised by the ESP32-S3. Source authority is withdrawn on disconnect or VBUS loss.
VBUS comparator status alone cannot measure delivered current or establish
overload behavior. See [Type-C power](../typec.md).

The OS uses one TinyUSB host stack. Its APIs in
[`sunstone_app.h`](../../include/sunstone_app.h) provide keyboard and mouse
events, [read-only storage](../usb2-host.md) with reads of up to 4 KiB across adjacent blocks,
[serial control by attachment](../usb-serial.md#addressing-serial-functions)
and UVC mode selection and frame acquisition. To pass a borrowed frame to
a decoder, [copy its slices](../../include/sunstone_usb_camera.h) into
application storage and release its token even if the copy fails.
The [vision application](../../apps/vision-control/README.md#use-a-usb-webcam)
uses this path. In the host model, a refused VGA queue woke the application
and it selected 320 × 240 on the same camera and received a complete frame.
Live inference still needs a camera check.

In the host model, holding
a receive buffer and delaying a write on one port left three others free
to exchange data. The checks cover cancellation, forwarding between ports,
detach during transmit and stale handles after address reuse. Each port
can hold one receive buffer. Rebuild clients for the extended identity
and receive structures. Pending keyboard snapshots coalesce per interface.
The [keyboard check](../../checks/usb-keyboard-client.py) confirms that
detaching one keyboard preserves a pending release from another.
`ss_input_event` discards queued presses and motion from a detached
interface. It delivers queued releases with the original attachment ID
before reporting the last disconnect. A full queue can drop releases.
Track [overflow](../../include/sunstone_app.h) with `ss_input_dropped`.
Concurrent traffic from multiple devices remains unverified. Device discovery is
independent of which class opens the host. A class call without its device
returns `SS_USB_NO_DEVICE` immediately while awaiting a first attachment. A
failed host reports `SS_USB_HOST_FAILED`. Workers can [wait for USB changes](../application-guide.md)
and recheck pending operations after each wake. The camera API binds one
camera at a time. The microphone and camera share one isochronous ring.

The TYPEC24 host accepts up to five high-speed USB2 hubs in series by default.
A [bus-powered hub](../usb2-host.md#bus-powered-hubs-stay-within-the-upstream-current-budget)
reserves 100 mA per external socket within the upstream agreement
(500 mA by default). The host model covers sharing the remaining current
between internal functions and a reduction in negotiated power. On 3-1 the hub declared 100 mA for its controller and four external
sockets reserved 400 mA. The keyboard declared 90 mA. No power refusal
was recorded for built-in port 5, whose function remains unidentified.
Two bus-powered hubs cannot run in series.
For four full-speed CDC-ACM devices across two hubs, keep
`SUNSTONE_USB_HOST_DEVICES` at 6 or more (default 127). The controller must
also provide at least six slots. [Hub depth](../usb2-host.md#usb2-hub-depth-and-device-capacity)
does not change the DMA reservation or the available source current.
In the [host model](../../checks/usb-host-classes.c), four devices echoed
distinct bytes. A write submitted at discovery waits for endpoint configuration.
Removing the second hub left the first three ports usable. Reconnecting it
gave the fourth device a new attachment and all four echoed again.
Cold boot with the complete tree and reconnecting the second hub during
traffic remain unverified on the board.

Gen1, extra hub modes and the PD DisplayPort source
profile have separate driver options and model evidence. They require an
explicit profile, admitted topology and, for SuperSpeed or DisplayPort,
COMB0 ownership. See the [class design](../designs/usb-host-classes.md) and
[host driver](../usb2-host.md).

Serial receive data and UVC frame slices can stay in ledger-backed
non-cacheable xHCI pages exposed through a read-only application mapping.
The controller's transfer completion makes received bytes available. A
release token returns the application's loan. A successful Disable Slot
ends the controller's access on disconnect. Outstanding loans still hold
their pages after detach and cannot be confused with a new attachment.
The controller, interrupt, memory and class fixtures exercise these
ownership rules. The webcam and ESP32-S3 runs demonstrate DMA and interrupt
completion for their tested transfers. See [DMA ownership](../usb-host-dma.md)
and the [xHCI DMA check](../../checks/a733-xhci-dma.py).

The registered host stop closes class admission, drains and halts xHCI,
retires its interrupt and outstanding class loans, restores the local host
platform and waits for Type-C shutdown. If host retirement fails, the owner
requests Type-C stop and attempts to finish or contain the FUSB302
control transfer on S_TWI1 before reset.
Uncertain state retains the affected resources and is recorded as a fault.
For a requested resident stop, the supervisor records faults and overruns
and can continue to reset at the stop bound. Empty-port retirement,
attached-device retirement and a forced fault in active DMA exercise
different paths. The first two have board results. See the
[USB stop owner](../../apps/os/client.c), [resident stop](../../apps/os/cpu-return.c)
and [xHCI stop check](../../checks/a733-xhci-stop.py).

## Measuring control during USB camera capture

The `usb-webcam` image reserves CPU4 for a 1 kHz control task and keeps the
normal local scheduler timers. Supply `--input control=PATH` with a file
containing `camera` and a newline. The task first takes 2,000 periodic readings
of an onboard boot-selection divider through GPADC. It drives header pin 36
(PD2) according to each reading and checks the pin data register. Leave pin 36
undriven. The requested output polarity alternates by period so that an
unchanging divider voltage still produces an observable waveform. The
application waits up to two seconds for the CPU clock owner to report readiness
without thermal throttling before taking the first sample.

The application repeats the control window while draining a USB webcam that
offers 1920 × 1080 MJPEG at 30 frames/s on TYPEC24. The driver uses its normal
isochronous interrupt batching. Without a camera, use `idle` and a newline to
run only the control window. Without a control input, the image captures
frames in the original format. The core declaration applies at boot in
all modes. It keeps movable services off CPU4 and reserves four of the
sixteen shared L3 cache ways for CPU0 and CPU4.

Use [the control decoder](../../apps/usb-webcam/control.py) with the runner's
`--decoder` option or pass it the resulting `output.bin`. The decoder reports
skipped releases, deadlines missed at GPIO write return, readback errors,
gaps in the sequence of published camera frames and control releases between
the first and last valid frame acquisitions. UVC assembly drops occur before
sequence assignment and are outside this count. The diagnostic requires a
GPIO write with verified readback in the control-only window and a verified
write completion between valid camera acquisitions when a camera is requested.
For the slowest completed output, the decoder separates wake delay, ADC call
time and the remaining time through GPIO write return. The ADC call reads the
latest conversion without a conversion timestamp. GPIO write
return includes dispatch and service time. Use a scope on PD2 to measure the
physical transition itself.

Each camera record checks the negotiated frame shape, slice sizes and JPEG
start marker. In `camera` mode the decoder's `--jpeg PATH` option saves the
first checked frame for independent decoding. Acquisition timestamps refer to the
application's receipt of frames. Physical control timing and camera continuity
under this workload remain unmeasured.

### Decoding MJPEG during the control window

Use `decode` and a newline in the control file to run the same two windows
with [VE0 JPEG decoding](../video-decode-os.md) in the second. Leave pin 36
undriven. The [camera task](../../apps/usb-webcam/camera.c) gathers each
frame into a 4,147,200-byte input range and releases the USB token before
submitting the JPEG. It reuses one decoder open and a 3,110,400-byte output
range for packed 1920 × 1080 YU12. The two ranges share one allocation.
The decoder still copies compressed data in and active pixels out.

The camera task averages each 8 × 8 block of the Y plane and rounds ties
up. It writes one 240 × 135 unsigned 8-bit image directly into the result
buffer. Before replacing each value, the task accumulates the absolute
difference from the preceding image. The report gives this sum as
`luma_sad` for each frame after the first. Both scene changes and exposure
changes can affect the sum. The task reuses the same 32,400 bytes throughout
the run and submits no inference jobs.

The host report lists each result with its USB assembly, application
acquisition and luma completion times on the system counter. Assembly time
has microsecond resolution and includes USB interrupt and service delays.
Sensor exposure time is unknown. The report separates three indicators
of load.

- `no_slot_drops_between_results` counts frame starts that found no free
  assembly slot between assembly of the first and last processed frames.
  Such frames receive no sequence number. The count does not measure
  transport errors or losses at the camera.
- `over_frame_period` counts decodes that returned more than one frame period
  after acquisition. The nominal period is 33.33 ms. The 250 ms deadline
  on open and each decode bounds a stall within the one-second progress
  window.
- `stale_results` counts luma results ready more than one frame period after
  USB assembly. Frames without an assembly time appear separately under
  `missing_assembly_times`.

Median and maximum durations separate queue delay, gather, USB release,
submission through hardware trigger, trigger to interrupt, interrupt
through pixel publication, return to the application and luma processing.
The interrupt-to-publication interval includes drain and cache maintenance.

Use `--jpeg PATH`, `--yu12 PATH` and `--luma PATH` together to compare the
last gathered JPEG with its decoded planes and reduced image. A failed
gather, release or decode stops processing. The report retains the JPEG
if complete and omits both pixel arrays on failure. The host
[camera check](../../checks/uvc-frames.py) exercises the application and
JPEG parser with simulated USB and decoder owners. Board timing and
decoded pixel accuracy remain open.

## Open work

1. Exercise the current resident image with an admitted, measured TYPEC24
   source under active traffic and a requested stop. Record final xHCI,
   interrupt and VBUS state. Check controlled fault containment separately,
   including a loss of attachment during stop and an application with
   outstanding DMA loans.
2. Qualify mouse input and keyboard reattachment, USB BOT media, additional
   serial bridges and sustained serial traffic with a compatible fixture
   such as a CP210x lidar adapter. Test camera continuity and CPU service
   cost over sustained capture, with competing owners active. The 1080p
   qualification uses 1 ms moderation. Measure the current SMP placement,
   with the host owner on the A55 elastic pool and its interrupt on core 0.
   The 40 µs moderation run that missed a PMIC deadline placed both owners
   on core 0 (entry `1797271401636214428-f4ceccce`).
3. Qualify loaded current and cutoff, wider hub topologies, Gen1 and the
   USB2 companion root, then PD/DisplayPort negotiation with a suitable
   sink. USB0 host requires a different electrical route from the fixed-sink
   TYPEC16. The V1.2 schematic shows USB1 data pads unconnected. USB2
   device/OTG and dynamic Type-C role changes remain open.
4. Measure USB0 device throughput and interrupt wakes in the current image,
   qualify full-speed operation and suspend/resume, and confirm physical
   channel reset and USB0 behavior during resident fault recovery.

## Evidence

See the [board USB records](../evidence/usb.jsonl).
[Type-C model records](../evidence/typec.jsonl) and
[USB0 service models](../evidence/usb-service.jsonl) document software evidence.
