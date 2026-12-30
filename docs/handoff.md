# SunstoneOS handoff

Start from a card-booted system, a USB development image or a host model.
The Orange Pi Zero 3W runs a partitioned FreeRTOS kernel with one trusted
application. Check [board state](#board-state-and-recovery) before hardware
work. See [follow-ups](#development-follow-ups) for open tests and blockers.
The [subsystem index](#subsystem-status) links to current limits and evidence.

[Issue 38](https://github.com/pedapudi/sunstoneos/issues/38) records the published v0.1 source.
[Issue 12](https://github.com/pedapudi/sunstoneos/issues/12) tracks the
source-built NPU toolkit. [MoveNet Lightning and Thunder](npu-conformance.md#pose-estimation)
each ran as one linked job on 3-1 and matched the reference on one image.
The [table detector](npu-conformance.md#document-layout) ran on 3-1 in
4.734 seconds. All 200 separator decisions agreed on one synthetic page.
[Typed graph execution](npu-conformance.md#typed-graphs)
on 3-1 covers integer and boolean expressions, multidimensional indexing,
compact RGB constants, masked Softmax, 64-bit indices and arithmetic,
BF16 conversions, dense bias, grouped transposed convolution, mixed joins
and per-axis conversions. A separate linked submission exercised
integer rescaling, masked narrow Softmax, live filters and GRU state.
One GRU byte differed from emulation. Both thermal checks were clear.
[Direct image windows](npu-conformance.md#direct-image-windows)
cut time by 45% on a three-example batch. The emulators differ from
silicon in low bits on inverse trigonometric functions and Erf.
On [Inception](npu-conformance.md#inception), shared SRAM rings and
streaming filters beat the reference by 1.8% with identical score codes.
The [signed classifier](npu-conformance.md#signed-image-classifier)
now runs in one job at 130.45 µs per frame versus 162.12 µs on 3-1.
Both binaries preserve their own scores. They still round differently.
Earlier linked FP32 products,
attention, convolution and pooling agreed with ONNX and LiteRT within
9.54 × 10⁻⁷. Attention
and average pooling differ from both emulators in low bits. Keep the packed
integer store out of word outputs even if the simulator accepts it.
The [graph application](status/npu.md)
compiled 29 binaries. [LeNet](npu-conformance.md#lenet) ran with linked
Softmax. [ShuffleNetV2](npu-conformance.md#rebuilt-shufflenetv2) matched
five score pairs at 2.65 ms per image against 2.95 ms for the published
graph. With [interleaved RGB](npu-conformance.md#interleaved-rgb) MobileNetV1
took 1.370 ms versus 1.421 ms for the SDK, with identical scores. MobileNetV2
took 1.371 ms versus 1.536 ms. Each matched its own emulator. Residual
rounding differs between compilers. Both [MobileDet](npu-conformance.md#object-detection)
outputs matched native emulation on a photo. The final CPU decoder has host evidence.
[Sin and Exp](npu-conformance.md#finite-binary16-inputs) matched
independent math on every finite half input. The host rebuilds the deployed
[Mimus pack](status/mimus.md) byte for byte. Fresh calibration now ignores
unused tile rows. All 32 recordings matched the emulator on 3-1, including
the three that differ from CPU text. Skipping 528 padded query blocks
and [reusing on-chip tensors](npu-conformance.md#encoder-layout)
cut recognition from 3.439 to 2.601 s for 260.504 s of speech. A second
32-clip panel took 2.820 s for 284.655 s. All its transcripts matched
the CPU. Both panels use development recordings.

The [v0.1 developer checklist](v0.1.md) is complete. On 3-1 the
[candidate in slot A](status/storage.md) started after a physical power
cycle and returned to the USB recovery loader (FEL) on command.
The [application checks](status/application.md) also confirmed successful
relaunches after missing input and a [GPU client failure](status/gpu.md#capabilities).

[Live vision and control](status/latency.md) ran alongside GPU planning on 3-3.
Measurements end at RAM. External GPIO timing needs a [return wire](../apps/vision-control/README.md#measure-the-control-output).
An [external simulation](status/application.md) ran the full walk on CPU.
[GPU contacts](status/gpu.md) matched six rankings with host preparation and
scoring. End-to-end accelerated simulation remains open.

[Engineering review and priorities](reviews/robotics-and-inference.md) ·
[Device and software constraints](reviews/device-constraints.md) ·
[Hardware inventory](hardware.md) · [Accepted goal](goal.md)

For a first application, follow the [programming guide](application-guide.md)
and [image build](os-image.md). For a deployed board, start with
[setup and login](designs/board-setup.md). If discovery fails, use the
[USB console](designs/system-information.md#diagnostics-over-usb) to distinguish
a missing network lease from a shell that has not started.

[Device selection](os-image.md#choosing-device-support) covers build and
boot options. Groups default on. Use `lsdev` to distinguish
[boot policy, activation and instance admission](os-device-services.md#device-model).
The RAM tests on 3-3 omitted all eight optional groups. On 3-1,
`disable=display` worked in RAM and from slot B with camera still enabled.

## Device integration

Repack [card updates](boot-slots.md) with the matching `SSINST03` installer.
An ordinary update or resume verifies the surviving slot before writing.
Declare GPU peers with `ss_gpu_shares`, even for one peer. If encoder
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
Use the [write and recovery rules](goal.md#preserve-recovery-and-storage) and [card-specific limits](sd-card.md).
Port 3-3 proved autonomous power-on into a slot that stops on completion.
The [replacement microSD on 3-1](status/storage.md) retained a 64 KiB
file across reset. Both `ssh-shell` images on the [8 MiB layout](boot-slots.md#card-layout)
booted on request. Slot A generation 3 (A3) is the default. Slot B
generation 2 (B2) holds the previous working image.
For subsequent power-on tests, use [`--observe-boot`](board-runner.md#observe-a-running-card-image)
on first contact. An ordinary job reboots the OS before recording the timeline.
No Wi-Fi settings or login were provisioned on 3-1. Neither loader
supports trials. Test [retained worker failures](designs/card-boot.md#the-boot-timeline-records-each-handover)
after autonomous restart. Before testing one-shot rollback, install a matching first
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
| [NPU](status/npu.md) | Resident inference during rendering, two-fetch Swish and multiply, backpressure, idle clock gating and clock changes across local stops | Qualify production graphs across fetches and recovery under load. Clock gating leaves the power domain on |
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
| [Mimus](status/mimus.md) and [CPU corpus](status/mimus-cpu.md) | The native pack processed 260.504 s in 2.601 s and matched CPU text on 29/32 clips. The deployed pack matched 27/32. GPU recognition took 2.667 s on a 20.46 s clip with no fallback. | Check how the remaining quantization differences affect recognition accuracy. Improve GPU throughput and qualify live end-of-speech latency |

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

**Build and tools.** Use [Mimus](mimus.md) from `port/sunstoneos`. Select
the pinned checkout by application name or pass `SUNSTONE_EXTERNAL_APPLICATIONS`
or `--application` for development. Repair a [failed landing](landing.md#retrying-a-failed-gate)
on the same branch. Rebuild older Mesa archives with `sdk/mesa/cross.py`.

**Placement and timing.** Use the [latency application](designs/scheduler-partitioned.md)
for control timing. Keep [bulk memory workers off the control core](designs/concurrent-accel.md#keep-bulk-memory-work-off-the-control-core).
Keep default IRQ saving unless the image passes the exception audit.
[Accelerator deadlines](designs/scheduler-dispatch.md) use absolute microseconds.
Pin NPU producers to `ss_npu_core()` before opening the queue. The
[speech workload](status/mimus.md) has a fast warm path, but accuracy
still matters. [GPU serial p99](status/gpu.md) reached 109.167 µs against
50 µs. Verify stalled GPU recovery with active DMA. Exercise a missing
interrupt under contention and measure [idle energy and external timing](reviews/avoidable-wakeups.md).

**Power and recovery.** [Critical thermal tests](status/power-thermal.md)
lowered the trip in RAM. They leave production trips, thermal equilibrium and
the race with a pending card reboot open. Shut down the sensor after DMA
and CPU retirement even during halt. [Early boot watchdog](designs/card-boot-chain.md)
recovery after a reset needs independent coverage. Keep High as default,
Low on request, idle gating and thermal protection. The [live GPU](designs/gpu-performance.md#bench-comparison)
changed clocks with NPU gated. The [synchronous NPU](designs/npu-lifecycle.md#compare-npu-clocks-between-local-stops)
stopped locally before each change. Keep the resident queue at its supported
point. Defer coordinated switching during recognition until needed.

**Resource lifetimes.** Keep the [DMA submitter](status/memory-dma.md#dma)
alive through retirement. Wait with `ss_i2s_wait_until`, finish with
`ss_i2s_write_last` and close capture before changing format or direction.
Only the playback submitter can stop HDMI or header playback. Check the
last sample and clocks externally. [PCM readers](designs/app-abi.md#replay-recorded-pcm-independently-of-i2s-capture)
do not reserve capture. Verify physical SD removal during DMA and camera
containment after a stalled write. [Host tests](status/storage.md) establish
software behavior only.

**Attachments.** [USB serial](usb-serial.md#addressing-serial-functions)
still needs [two powered hubs](https://github.com/pedapudi/sunstoneos/issues/18),
four simultaneous streams and device reset under load. [CAN](can.md) needs
peers for candleLight, SLCAN and SPI3 MCP2515. The CAN FD 500 kbit/s nominal,
2 Mbit/s data and 64-byte case is modeled. Check UART and RS-485 turnaround
externally. The [UART2 loopback](status/buses-rtc.md#uart) was internal.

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
3. **Verify fallback on 3-1.** Keep B2 intact and verify that the loader
   selects it if A3 fails its digest check. The owner released the replacement
   card for erasure. Use [bounded captures](boot-slots.md#owner-released-scratch-cards)
   for boot changes. Normal write approval covers FAT32 only. Keep the
   [preservation rules](goal.md#preserve-recovery-and-storage) for other media.
   Port 3-3's 589-sector restore file omits FAT32.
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
