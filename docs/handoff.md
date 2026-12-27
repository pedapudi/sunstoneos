# SunstoneOS handoff

**26 December 2026.** The Orange Pi Zero 3W runs a partitioned FreeRTOS
kernel with one trusted application. Work can now start from a card-booted
system, a USB development image or a host model. On 3-3, [live CAM1 inference](status/latency.md)
processed 1,800 frames at 1080p in one minute. During that minute the GPU
completed 80,545 planning batches and all 60,000 ADC-to-memory commands
met their deadlines. The [camera profile](status/camera-isp.md) matters.
A separate audio test
reused the DMA channel on 3-3 from a 16 kHz mono capture for
44.1 kHz stereo playback in internal loopback. On 3-1 the [video engine](status/video.md)
returned exact pixels for 720p High and 1080p Baseline H.264, and for
four 2048 × 1080 HEVC pictures across three calls on one open. A second
run cropped all four edges. Each 2038 × 1070 output matched the same
crop applied to the FFmpeg reference. The decoder keeps the full coded
frame for prediction. The encoder
also closed a 36-frame VGA H.264 stream and reopened for JPEG on one boot.
The JPEG matched the standalone output.
[G2D](status/display-g2d.md) copied a 1080p rectangle from a 1440p source
without disturbing the destination padding. It also scaled a saved NV12
frame with unequal plane strides. G2D and the JPEG encoder can share
one VGA input allocation. Image quality, external timing
and fault recovery still need work.

An [external application](status/application.md) ran 17 seconds of a
quadruped walk in 1.780 s on one A76. Both front feet reached a 9.5 mm
step. [PowerVR](status/gpu.md) solved coupled contacts for 96 candidates
at six fixed poses. The host built the matrices and scored the results.
All six rankings matched MuJoCo. The full walk still runs on the CPU.

[Accelerator dispatch](designs/scheduler-dispatch.md) uses absolute microseconds.
GPU contexts and NPU submissions share `SS_ACCEL_NORMAL`, `SS_ACCEL_LOW`
and `SS_ACCEL_HIGH`. On 3-1, [native and Vulkan compute](status/gpu.md#compute-interruption-latency)
switched grids in 111–117 µs from queue update to urgent kick. Rebuild
older Mesa archives with `sdk/mesa/cross.py`. The [NPU](status/npu.md)
ran urgent work between linked stages with the tensor still on device.
Keep [bulk memory work off the control core](designs/concurrent-accel.md#keep-bulk-memory-work-off-the-control-core).
On 3-3, [priority lending](designs/scheduler-realtime.md) let an urgent
ADC call finish during a competing CPU0 workload. Eight-core QEMU also
verified withdrawal after deferred task deletion. The [GPIO timing
check](../apps/vision-control/README.md#measure-the-control-output)
still needs a physical return wire.

Host models cover USB wait isolation, idle HDMI, console and radio notifications,
UART receive and transmit, RS-485 timing, SD and file waits, and priority
loans. The [CPU0 diagnostic](designs/scheduler-latency-measurement.md#real-time-wake-qualification-uses-local-timers)
reports time in the interrupt-wait path. Electrical power, untraced UART
latency and external RS-485 turnaround remain unmeasured.
See the [wake conditions and remaining opportunities](reviews/avoidable-wakeups.md).

[Engineering review and priorities](reviews/robotics-and-inference.md) ·
[Device and software constraints](reviews/device-constraints.md) ·
[Hardware inventory](hardware.md) · [Accepted goal](goal.md)

For a first application, follow the [programming guide](application-guide.md)
and [image build](os-image.md). For a deployed board, start with
[setup and login](designs/board-setup.md). If discovery fails, use the
[USB console](designs/system-information.md#diagnostics-over-usb) to distinguish
a missing network lease from a shell that has not started.

[Device selection](os-image.md#choosing-device-support) covers display, CSI
camera, PCIe with NVMe and deinterlacing at build or boot. The build can
also omit Bluetooth alone, the shared radio, GPU or NPU. All default on.
Port 3-3 ran [hello-compute](status/application.md) from RAM with all eight
groups omitted. Its 1 MiB input produced the expected checksum, and the board
returned to FEL. Port 3-1 verified `disable=display` in RAM and on the
[replacement card](status/storage.md). Slot B skipped the display task,
kept the camera task and wrote no sectors on a repeated locale setting.
The temporary files are gone. QEMU verified that disabling all four
boot-selectable groups removes four tasks. Use `lsdev` to distinguish
[boot policy, activation and instance admission](os-device-services.md#device-model).

## Device integration

Repack [card updates](boot-slots.md) with the matching `SSINST03` installer.
An ordinary update or resume verifies the surviving slot before writing.
Rebuild callers for the wait set and USB camera frame layout. If encoder
reap returns [`SS_VIDEO_ENCODE_RETAINED`](designs/video-encode.md), stop
waiting and leave both buffers untouched. After an uncertain [SLCAN](can.md#slcan)
write, reset the adapter’s command parser before reuse. Host models cover
these failure paths. Physical fault recovery remains unverified.

`SS_WAIT_TIME` adds UTC changes
to USB, serial and GPIO waits. [NPU admission](application-guide.md)
can reject stale work before tensor handoff. The [MCP2515](can.md)
checks expiry before asking the controller to transmit.
Select a [USB microphone](../include/sunstone_usb_mic.h) by attachment.
Release each borrowed period before the next read, even after unplug.
Select a [USB CAN stream](can.md) by attachment and channel. Channels share
the adapter endpoints. Deadlines cover the host queue up to USB submission.
[Worker supervision](status/latency.md) detected a stalled task on 3-1 at
513 ms for a 500 ms window while main continued. The watchdog reset
returned the board to FEL with the correct token. This single observation
cannot establish a motor deadline.
[NVMe](../include/sunstone_nvme.h) reads and writes now take a fourth argument
for the confirmed block count, including on partial failure. The
[application guide](application-guide.md) covers waiting on USB, UART and GPIO,
[borrowed I2S periods](i2s.md), [CAN observations](can.md) and USB microphones.
The [GPIO owner](designs/header-gpio-pwm.md) counts serviced edges without a
ring and restores timed outputs without client polling. Measure actual pulse
loss and expiry jitter with a peer. The [ADXL345](../sdk/adxl345/README.md)
and [MPU-6050](../sdk/mpu6050/README.md) examples need physical data-ready
interrupts. The [PPS helper](../sdk/pps/README.md) needs a reference clock.

The [socket API](../include/sunstone_tcp.h) selects Wi-Fi by default.
Define `const unsigned ss_usb_ethernet = 1;` in the application to put
lwIP and the socket queue on the [USB Ethernet](status/usb.md) owner.
Keep `SUNSTONE_RADIO=ON` for the shared stack. Use a CDC ECM adapter,
check its address with `net`, reconnect that adapter and verify DHCP and
a fresh SSH command. On Wi-Fi, verify that a failed saved profile yields
to another visible network. Both paths have host coverage only for these
recovery cases. On 3-1 a deliberate station disconnect ended SSH. A
[fresh command](status/ssh.md) succeeded in the same boot after 2.619 s.
A second [SFTP run](status/ssh.md) interrupted an overwrite after 16,000
acknowledged bytes. The original survived and a new upload succeeded.
The AP stayed up. Exercise actual AP loss and DHCP server change next.
The [inventory](hardware.md#subsystem-expansion) links the issues.

## Host checks awaiting hardware

- GPU submissions now recheck expiry before the doorbell write. The NPU
  uses a timer to detect a missing interrupt even when a higher
  priority task prevents its owner from running. Verify both under contention.
  The GPU worker now rechecks faults on attached contexts before sleep.
  Destroy those contexts before closing the primary. NPU shutdown reaps
  only jobs the device queue accepted. Exercise these paths on hardware.
- HDMI checks for disconnect after a page flip latches. Keep both frames
  alive until shutdown succeeds. [ISP0](camera-isp0.md) checks cold state before attaching
  DMA and checks both memory paths for faults on completion. Prove that
  outstanding writes and page walks drain before connecting replay to the OS.
- NVMe rejects stale queued requests after reopen. Test with an endpoint.
  [Boot trials](boot-slots.md#try-a-candidate-on-a-working-image) now span
  the supervisor, RTC request, first stage, loader and SD owner in host tests.
  The installer verifies the serving image before writing a pending slot.
  Both cards still need a trial-capable boot chain. A software reset
  does not establish recovery after watchdog expiry.

Host checks preserve active HDMI scanout on an unsupported mode request
and report playback failure if the sink refuses audio or disconnects.
Run [display-test with PCM input](i2s.md#hdmi-output) on a 1080p60 HDMI
sink advertising stereo 48 kHz PCM. Check both channels and the end of
the recording at the receiver. The display service checks configured DSI
timings and reads DisplayPort hot plug without revoking USB on stale
status. Both outputs still need board bindings and scanout.

[USB](status/usb.md) models cover deeper hubs, camera selection above 64 fps,
multi-block disk reads, CAN adapter selection and replacing one of six held
keys while changing modifiers. The [USB file reader](../sdk/usb-file/usb_file.h)
can locate a single primary FAT32 partition on a 512-byte device. Test removal
during a read and replacement on the same port. When one interrupt covers several MJPEG
frames, the host model drops only the frame with a missing packet.
A refused periodic endpoint allows a smaller camera mode or leaves the
microphone idle while a sibling keyboard continues.
The host model replaces a keyboard that reconnects before the next hub status read.
Test rapid reattachment and disconnect with borrowed buffers on hardware.
Test CAM2 and the OV5640 when available.
Verify [I2S](i2s.md) clocks at the pins. Reopening mSBC capture clears
the previous stream's audio in the host model. Check this on a headset.
On [microSD](status/storage.md), in-place writes
can survive a power loss in part. Use staged replacement for atomic updates.

## Board state and recovery

On 3-3, [CAM1](status/camera-isp.md) beside the fan header identifies
the [Waveshare RPi Camera (B)](https://www.waveshare.com/rpi-camera-b.htm)
as an OV5647. Capture works through 2592 × 1944. Use the 24 MHz profile for 1080p at 30 fps.
Leave the working connection in place. The [ribbon](camera.md#connector-routes-require-module-specific-electrical-verification)
previously heated in a different orientation. Disconnect power before
handling either socket. Sensor color bars fill the ten-bit range.
[Live controls](camera.md#live-ov5647-exposure-and-gain) changed manual
exposure and gain and restored automatic mode during one VGA stream
without dropping frames. The owner reported a dark room after the run.
The low [RAW10 values](status/camera-isp.md) fit those conditions. Compare
a fixed target at two known light levels before changing exposure control.
[Live vision](../apps/vision-control/README.md#use-cam1)
selects automatic exposure with `csi` and fixed exposure with `fix`.

<a id="coordinator-launch-and-capture"></a>

Ports `3-1` and `3-3` identify the host connections in the records. Recheck
identity, permissions, per-port ownership and recovery state with the
[runner](board-runner.md). Past results cannot tell you which image is running
now. Bench OS runs end in reset. Standalone returning probes have a different
DRAM contract. Preserve failed instances and their evidence for recovery.

Both boards have microSD and lack eMMC and UFS. Keep UFS probing disabled.
Use the [write and recovery rules](goal.md) and [card-specific limits](sd-card.md).
Port 3-3 proved autonomous power-on into a slot that stops on completion.
The [replacement microSD on 3-1](status/storage.md) retained a 64 KiB
file across reset and booted slot B (`ssh-shell`) on request. USB was
ready in 6.088 s. The console answered `info` and `net` and returned to FEL.
Slot A holds `hello-compute`. The [8 MiB layout](boot-slots.md#card-layout)
fits two 16 MiB slots inside the 68 MiB reservation. No Wi-Fi settings
or login were provisioned. The installed image predates slot reporting.
On a new build, `info diag/boot-timeline` can identify the running slot
and generation when the loader supplies them. It also reports main entry
and result publication. Neither confirms application health. The [boot timeline](designs/card-boot.md#the-boot-timeline-records-each-handover)
can report a retained worker failure after autonomous restart. Test this
on hardware. Before testing one-shot rollback, install a matching first
stage and loader with a verified fallback. Trial confirmation requires
application approval and a fresh supervisor check.
On 3-1 the [USB hub](status/usb.md) `17ef:103a` draws power from the board.
It has no external supply despite reporting self power. The [USB2 budget](usb2-host.md#bus-powered-hubs-stay-within-the-upstream-current-budget)
covers its 100 mA controller and four external sockets. Port 3 admitted the
90 mA keyboard. Port 2 refused the XIAO's 500 mA request. Use a direct
connection or a powered hub for serial. Opening serial may reset the XIAO.
The inventory left the source off on return.
Keep default USB power on both boards.
The [6 W profile](typec.md#bounded-pd-and-displayport-profile) has
model coverage. It needs measurements at the connector under load and
a PD sink to verify message timing, negotiated power and recovery.
No DSI panel is attached. The board has no built-in microphone.

## Subsystem status

Read each linked file for image, fixture, evidence and remaining work.
The rows combine observations from different revisions. No single image has
passed all of them. Host models check software behavior. Only the
[board records](evidence.md) establish physical results.

| Subsystem | What the evidence supports | What remains |
| --- | --- | --- |
| [CPU](status/cpu.md) and [topology](status/cpu-topology.md) | Eight cores run application workloads. Movable workers can share an affinity mask covering both A76 cores. | Repeated startup, longer application workloads and fault containment |
| [Scheduler](status/scheduler.md), [locks](status/scheduler-locks.md) and [latency](status/latency.md) | The CPU0 one-shot timer reduced quiet interrupts by 87–89% and met the secondary-core timing allowance. The fast control interrupt met its timing goal. | CPU7 exceeded 10 µs p99.99 with a local memory stream. Measure hardware idle residency and lock delays under load |
| [Memory and DMA](status/memory-dma.md), [large regions](status/large-regions.md) | The GPU and media owners hold allocations in the ledger. Host checks cover late completion, early close and retained buffers. | Qualify buffer retirement and fault containment on each DMA master |
| [Power and thermal](status/power-thermal.md) | The CPU recovered from a 44 °C test trip with both queues open. A separate 94.654 s Vulkan and speech run stayed at NORMAL across 758 readings. | Production trips, rail measurements and management firmware handoff |
| [GPU](status/gpu.md) | 21,600 exact Vulkan frames on two queues alongside 10,800 matching speech tiles, compute, two-client restart after injected timeout and checked recognition | Recovery with active DMA and lower job latency |
| [NPU](status/npu.md) | Resident inference during rendering, two-fetch Swish and multiply, backpressure, idle clock gating and clock changes across local stops | Five speech transcripts differ from CPU. Qualify production graphs across fetches and recovery under load. Clock gating leaves the power domain on |
| [Driver timing](status/driver-realtime-audit.md) and [device classes](status/device-classes.md) | Owners handle requests, interrupts and deadlines. Class APIs cover selected device families. | Bound time in queues, distinguish wait timeout from device retirement and report failures to callers |
| [Buses and RTC](status/buses-rtc.md) | Internal UART loopback, SPI transfers, timers and immediate ADC reads. Port 3-3 also completed interrupt-driven fresh reads | External UART and SPI peers, signal measurements and recovery with real sensors |
| [USB](status/usb.md) | USB0 exchange, host serial, keyboard and 1080p30 MJPEG capture. Host checks cover camera mode recovery and [USB and header CAN](can.md). | Concurrent camera and control timing, removal under load and additional devices |
| [Storage](status/storage.md) | 200 MHz SDR104 reads on both ports, scoped writes, remount, recovery after two resets and card boot | Interrupted installation, updated filesystem behavior and longer service operation |
| [Wi-Fi and Bluetooth](status/radio.md) | WPA2, DHCP, TCP reconnect, LE, Classic and emulated voice during Wi-Fi uploads | External access-point loss, scan recovery under load, real headset capture and long sessions |
| [SSH and console](status/ssh.md) | Shell, exec, SFTP and application commands. Host tests cover USB reporting of listener startup and failure. | Test recovery through link changes and resource pressure |
| [Audio](status/audio.md) | Recorded PCM and Bluetooth voice captures. I2S0 internal loopback verified 16 kHz mono and stereo playback and a switch to 44.1 kHz stereo. | Verify the last sample and clock timing externally. Microphone and physical headset remain open. |
| [Camera and ISP](status/camera-isp.md) | CAM1 delivers OV5647 RAW10 in all four modes on 3-3. Live inference works at VGA and 1080p. | Scene brightness, CAM2, OV5640, ISP0 and retirement after faults |
| [Display and G2D](status/display-g2d.md) | HDMI disconnected detection, VE0 to G2D conversion of a saved JPEG, output-axis flips after a 90° rotation and exact 224 × 224 scaling from generated YUYV and VGA NV16 | Live camera conversion, active HDMI flips and shutdown, DSI and DisplayPort integration and sinks |
| [Video](status/video.md) | Selected JPEG, H.264, HEVC and deinterlacing operations | More streams, error recovery and safe handoff between capture, codecs and consumers |
| [PCIe and NVMe](status/pcie.md) | 3-3 passed the supply check, locked the PHY and closed cleanly after a link timeout. Host tests verify lease retention after a failed stop | Link training with an endpoint, NVMe transfers and containment on failure |
| [Security](status/security.md) | Trusted EL1 application, stack guards, identity and bring-up entropy | Crypto Engine ownership and known answers, production entropy qualification |
| [Applications](status/application.md) and [QEMU boot](status/qemu-os-boot.md) | Integrated images, bench execution and modeled startup | Check the intended image, boot path and resources on the board |
| [Mimus](status/mimus.md) and [CPU corpus](status/mimus-cpu.md) | The pinned build processed 260.504 s of speech in 6.459 s on CPU and 3.434 s with the NPU. All 32 matched their respective backend references. CPU and NPU agreed on 27 transcripts. Checked GPU recognition took 2.667 s on the 20.46 s clip with no fallback. | The SDK reproduced all five differences. Input rounding alone preserved the CPU transcripts. Localize the encoder differences and improve GPU throughput. Qualify live end-of-speech latency |

## Decisions for the owner

1. **Old radio results that may hold the names of nearby networks.**
   - *Context.* Before commit `691e349e2` (2026-11-14), the radio image's scan record kept each access point's
     network name (SSID). The image now records only the access point's hardware address, frequency and signal
     strength. `tools/radio_result.py` refuses a record that carries any name bytes, and `tools/evidence.py` keeps
     addresses out of committed evidence. Nothing from those old results is in the repository.
   - *What remains.* The November review flagged 28 radio runs from before that commit in the local board queue,
     `~/.cache/sunstoneos/board-queue/entries/<run>/run/`: 27 runs from 2026-11-03, submitted by the radio staging
     work, and one from 2026-11-14. The prior review left their contents unexamined.
   - *Options.* Delete those runs' result files, or keep them as they are. An earlier report called them
     "the 11-06 results"; the queue holds no radio run from that date.

2. **Which cores must meet the latency regression allowance?** The current
   decision treats CPU0 as a service core and reports its results separately.
   For each secondary core, compare the worst busy wake over three runs to
   that core's baseline, including the first wake after a load change. The
   allowance is 1 µs above baseline. The absolute task target is separate.
   CPU0 handles PMIC and other services. Timers run locally by default, and
   selected service tasks can move among eligible A55 cores. Including CPU0
   would require bounding service delays there. [Timing policy](status/latency.md)

<a id="open-branches"></a>

## Development follow-ups

**Build and tools.** [Mimus](mimus.md) now builds from its published
`port/sunstoneos` branch. Select the pinned checkout by application name
or pass `SUNSTONE_EXTERNAL_APPLICATIONS` for development. The gate accepts
`--application`. After a [failed landing](landing.md#retrying-a-failed-gate),
repair the same branch so the next attempt can reuse unaffected checks. Use the [latency application](designs/scheduler-partitioned.md)
for control timing. Its report layout is unchanged. NPU model lists use
JSON. The runner always enforces admission and rail preparation.

**Application placement.** The OS preserves the affinity requested at init.
Pin an NPU queue producer to `ss_npu_core()` before opening the queue.
The [paired rendering check](designs/gpu-vulkan-on-board.md) uses two alternating
speech tiles. The resident owner wakes when bootstrap settles, including
a terminal fault. The OS reserves the [NPU pool](designs/npu-resources.md#the-pool)
on the runtime’s 2 MiB group boundary. On
3-1 the [two-fetch Swish and multiply pair](npu.md#prepare-swish-and-multiplication-across-two-fetches)
verified both outputs after gated idle and replay. The [speech workload](status/mimus.md)
alternated 90 and 512 frames for 210 transcriptions on eight CPU workers with
NPU assistance. A 1,024-frame clip took 0.01801× audio duration after warmup. A separate [GPU run](status/gpu.md)
on 3-1 completed 40,056 jobs and verified all 520 vector output words.
The queue shut down cleanly. The serial p99 reached 109.167 µs against
a 50 µs goal. The injected timeout caught a peer completion pending.
The host model drains timeout and reset records at shutdown after
isolation and retains all jobs if isolation fails. Recovery from a
stalled GPU with active DMA still needs proof.

**Sustained concurrency.** [Vision and control](designs/concurrent-accel.md#vision-and-control)
processed live VGA at 60 fps with automatic exposure selected. The
[longest frame](status/latency.md) took 4.028 ms from the DMA completion
interrupt. All 60,000 commands matched replay and reached RAM within
80.292 µs. The GPU checked 540,984 jobs. In [replay on 3-1](status/latency.md), all 60,000 commands reached RAM
within 80 µs each. All 1,800 saved 1080p frames met their deadlines and
matched the simulator. Check [USB input](../apps/vision-control/README.md#use-a-usb-webcam)
with a 1080p MJPEG webcam on TYPEC24. Measuring recognition accuracy
requires a model with documented classes and labeled inputs.

In a separate run the [1 kHz controller](status/latency.md)
waited for a new ADC conversion at each release and wrote 60,000 commands
to RAM while both accelerators and four memory streams ran. All commands
matched replay. Wake p99.99 was 5.458 µs. The longest release-to-store
time was 306.292 µs, which puts conversion completion within 307 µs of
the store for every command in this minute.
A separate comparison found that a memory stream on the reader’s own
core raised wake p99.99 above 10 µs. Keep bulk memory workers off that
core when timing matters. Measure external sensor acquisition and actuator timing
on the actual application. Keep the default IRQ save unless the linked
image passes the exception audit.

**Recovery.** A [critical thermal stop](status/power-thermal.md) supersedes
a pending card reboot even during core parking. The host model covers this
race. On 3-1 the owner received both a data-ready interrupt and a
hot alarm. RAM tests lowered the software trip. On 3-3 the GPU and
NPU both had outstanding jobs across the comparison and retired them
before the stop. On 3-1 a fresh trip also worked after halt. Both
boards returned to USB recovery with WDT0 off.
The [early boot watchdog](designs/card-boot-chain.md) still needs
independent recovery coverage after a watchdog reset.

**Cooling under load.** On 3-3 the [Vulkan admission call](designs/gpu-vulkan-on-board.md)
started during a 44 °C CPU test trip and returned successfully at NORMAL
168.597 ms later. The NPU finished an inference during cooling. All 2,040
frames and 1,020 inference outputs matched. The call interval includes
scheduling delays. Production trips and thermal equilibrium remain open.

**GPU clock changes.** On 3-3 the [live GPU](designs/gpu-performance.md#bench-comparison)
ran at 1008, 600 and 1008 MHz in one firmware session. All eleven jobs
matched. Each change took about 27 ms including readback. The NPU was
gated. The voltage values describe the PMIC selector.

**NPU clock changes.** On 3-1 the [synchronous NPU service](designs/npu-lifecycle.md#compare-npu-clocks-between-local-stops)
stopped locally before each switch and restarted at 492 MHz and then
852 MHz. All 40 outputs matched under eight-core load. Keep the resident
queue at its supported operating point. The clock comparison used the
synchronous service’s reopen path.

**Power and recovery.** Keep High as the default, Low on request, idle
clock gating and automatic thermal protection. The [performance owner](designs/performance-modes.md#os-integration)
rejects further commands after a terminal fault. A critical trip during
halt still requires sensor shutdown after DMA and CPU retirement.
Prioritize physical containment and recovery. Defer coordinated clock
switching during recognition until an application needs it.

**Board results.** On 3-3 [continuous I2S playback](status/audio.md)
restarted after cancellation. All 4,096 samples across four periods matched
in 16 kHz mono internal loopback. On 3-1 two tasks observed the [same RTC alarm](status/buses-rtc.md#rtc-and-watchdog).
The [JPEG decoder](status/video.md) changed resolution twice in one session.
The corrected host decoder verified clean shutdown from the saved capture.

**OS services.** Use `ss_dma_submit(src_offset, dst_offset, bytes)` for
copies between reserved pages. A [worker on 3-3](status/memory-dma.md#dma)
copied a full page and a shifted range by interrupt. Both margins stayed
intact. Keep the submitting task alive through retirement.
On 3-3 a 1,028-byte copy completed during [stereo playback](status/audio.md).
The main task cancelled playback, waited for retirement and started a
second clip. Every sample matched in internal loopback. The submitting
task can use `ss_i2s_wait_until` for capture, playback or cancellation.
Call `ss_capture_close()` before changing capture format or switching to
playback. Use `ss_i2s_write_last` for the final full or partial period. Internal
loopback verified a final 505 stereo frames and 14 silent words. Check
the last frame and clock timing on the header with an external receiver.
[PCM readers](designs/app-abi.md#replay-recorded-pcm-independently-of-i2s-capture)
borrow recorded samples without reserving the capture device.

Device owners use one base priority for task creation and priority lending.
USB camera frames stay borrowed until release, including across detach.
G2D and video decode calls wait for completion internally.
The [layering audit](layering-audit.md)
describes the storage boundary, board task slots and shared allocation
rules. In the host model a held receive buffer and stalled write on one
[USB serial port](usb-serial.md#addressing-serial-functions) leave other
ports usable. The [two-tier image](status/usb.md) supports four serial devices
across two self-powered hubs. In the host model all four echoed their first
write immediately after discovery. Three kept working while the second hub
was removed. The fourth returned with a new identity. [Physical testing](https://github.com/pedapudi/sunstoneos/issues/18)
still needs both hubs, simultaneous traffic and a device reset under load.
[CAN](can.md) needs physical peers for USB candleLight, serial SLCAN and
SPI3 MCP2515. The host model covers a 64-byte CAN FD frame at 500 kbit/s
nominal and 2 Mbit/s data. Readers see overflow even if no more frames arrive.
The [USB and SSH consoles](designs/system-information.md) share `df` and
[Wi-Fi settings](status/radio.md#provisioning-and-status). Host checks
cover TCP end of stream versus failure, [Bluetooth stream closure and
reopening](status/radio.md), and [FAT names and directory lifetimes](status/storage.md).
The [application guide](application-guide.md) covers worker waits for GPIO,
RTC, UART and Bluetooth LE. Port 3-3
passed [UART2 internal loopback](status/buses-rtc.md#uart) with separate
reader and writer tasks.

**Integration.** In host tests, a DHCP renewal that changes only the
gateway wakes senders waiting for ARP once lwIP accepts the lease. After
lease loss, the stack drops queued frames and partial IPv4 datagrams
in both directions, even when the same address returns. Only the
task that submitted HDMI or header playback can stop it. Headset capture
stops even when its event queue is full and delivers the stop event before a new recording starts.
Wi-Fi recovery retires keys when the last transfer drains. The SD model
stops on card removal even after interrupt masking. The camera model
retains mappings if the final write never completes. Verify both devices
during physical DMA faults.

1. **Recover SSH after external access point loss.** [Host checks](status/radio.md)
   cover a full firmware event queue and failed key renewal.
   Use a controlled access point and an image with `SUNSTONE_MANAGEMENT=ssh` and an existing login. Observe
   `wifi status` and `net` over USB during loss and return. Run a fresh
   SSH command at the reacquired address. A listener can outlive the
   lease. This test remains open until a controlled access point is available.
2. **Check Bluetooth audio on a headset.** Exercise discovery, capture,
   disconnect and reopen through the [Classic API](designs/bluetooth-classic-api.md).
   Queue loss counts 7.5 ms frames for mSBC. For CVSD, the host model
   verifies [lost byte counts](../include/sunstone_classic.h) when every
   packet length is known. A zero count on a loss marker means unknown.
   [Transcript differences](status/mimus.md#transcript-differences) remain open.
3. **Check cold power-on and physical fallback on 3-1.** The replacement
   card passed a [supervised boot](board-runner.md#boot-the-card-once).
   Fallback to A has host coverage only. The owner released this card
   for erasure. Use [bounded captures](boot-slots.md#owner-released-scratch-cards)
   for boot changes. Normal write approval covers FAT32 only. Keep the
   [preservation rules](goal.md) for other media. Port 3-3's 589-sector
   restore file omits FAT32.
4. **Qualify concurrent operation.** Start with the [1 kHz control task](status/usb.md#measuring-control-during-usb-camera-capture)
   and an undriven header pin 36. Use the idle case without a camera.
   With a webcam, run `camera` and then `decode`. The [saved frame checks](status/display-g2d.md#g2d)
   cover decoded planes, every scaled pixel and 60 conversions across a
   VE0 restart with G2D open. The decoder also rejected an incomplete
   frame without changing either output surface. Measure frame age and drops on the
   [live pipeline](reviews/robotics-and-inference.md#run-a-media-pipeline).
   Measure missed deadlines and physical GPIO timing. Keep submitted HDMI
   frames immutable through shutdown. Verify DMA retirement and the
   [halted readback rules](designs/failure-return.md) before trusting a snapshot.

[Precise waits](https://github.com/pedapudi/sunstoneos/issues/13) and
[joined NPU jobs](https://github.com/pedapudi/sunstoneos/issues/15) are closed.
[UART](https://github.com/pedapudi/sunstoneos/issues/14) still needs an external
loopback. [Tickless idle](https://github.com/pedapudi/sunstoneos/issues/16)
reduced [quiet timer interrupts](status/latency.md#cpu0-one-shot-timer-wakes).
On the [native counter clock](status/scheduler.md), catch-up services overdue
local alarms without adding elapsed time twice. QEMU covers a missed timer
and low-word rollover. Idle residency and energy use remain unmeasured.
[Larger SD reads](https://github.com/pedapudi/sunstoneos/issues/17) passed
a read-only comparison on 3-1. Keep the 2,040-sector default. The
8,192-sector limit gained 2.5% throughput but required 3 MiB plus 4 KiB
more staging memory and raised the longest request from 11.936 to
46.039 ms. A [modeled stop](status/storage.md) during re-identification
or the final identity lookup retired the media without another read or
interrupt rearm. The owner keeps the earliest
observed stop deadline through interrupt masking, close and retention.
A failed read retires the session even if the stop prevents recovery
from starting. Verify physical DMA containment separately.

Follow the [landing workflow](landing.md) for integration. The
[development flow review](reviews/development-flow.md) explains how to
compare validation time, retained space and host writes. A reused image
keeps the revision that produced its bytes. The gate records the commit
it tested separately.
