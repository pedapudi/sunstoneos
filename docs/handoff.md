# SunstoneOS handoff

**22 December 2026.** The Orange Pi Zero 3W runs a partitioned FreeRTOS
kernel with one trusted application. Work can now start from a card-booted
system, a USB development image or a host model. The CPU and both accelerators ran
together for a minute and stopped cleanly. Both queues also stayed open
through CPU cooling. A periodic reader met all 1 ms deadlines
under load. Task wake latency and fault recovery still need work.
[Engineering review and priorities](reviews/robotics-and-inference.md) ·
[Hardware inventory](hardware.md) · [Accepted goal](goal.md)

For a first application, follow the [programming guide](application-guide.md)
and [image build](os-image.md). For a deployed board, start with
[setup and login](designs/board-setup.md). If discovery fails, use the
[USB console](designs/system-information.md#diagnostics-over-usb) to distinguish
a missing network lease from a shell that has not started.

## Board state and recovery

<a id="coordinator-launch-and-capture"></a>

Ports `3-1` and `3-3` identify the host connections in the records. Recheck
identity, permissions, per-port ownership and recovery state with the
[runner](board-runner.md). Past results cannot tell you which image is running
now. Bench OS runs end in reset. Standalone returning probes have a different
DRAM contract. Preserve failed instances and their evidence for recovery.

Both boards have microSD and lack eMMC and UFS. Keep UFS probing disabled.
Use the [write and recovery rules](goal.md) and [card-specific limits](sd-card.md).
Port 3-3 proved autonomous power-on into a slot that stops on completion.
Port 3-1 proved boot-once. Its independent power-on check remains open.
No MIPI camera or panel is attached. The board has no built-in microphone.

## Subsystem status

Read each linked file for image, fixture, evidence and remaining work.
The rows combine observations from different revisions. No single image has
passed all of them. Host models check software behavior. Only the
[board records](evidence.md) establish physical results.

| Subsystem | What the evidence supports | What remains |
| --- | --- | --- |
| [CPU](status/cpu.md) and [topology](status/cpu-topology.md) | Eight cores run application workloads. Movable workers can share an affinity mask covering both A76 cores. | Repeated startup, longer application workloads and fault containment |
| [Scheduler](status/scheduler.md), [locks](status/scheduler-locks.md) and [latency](status/latency.md) | The CPU0 one-shot timer reduced quiet interrupts by 87–89% and met the secondary-core timing allowance. The fast control interrupt met its timing goal. | Task wakes exceeded the 10 µs p99.99 goal. Measure hardware idle residency and lock delays under load |
| [Memory and DMA](status/memory-dma.md), [large regions](status/large-regions.md) | The GPU and media owners hold allocations in the ledger. Host checks cover late completion, early close and retained buffers. | Qualify buffer retirement and fault containment on each DMA master |
| [Power and thermal](status/power-thermal.md) | The CPU recovered from a 44 °C test trip with both queues open. A separate 94.654 s Vulkan and speech run stayed at NORMAL across 758 readings. | Production trips, live accelerator transitions and management firmware handoff |
| [GPU](status/gpu.md) | 21,600 exact Vulkan frames on two queues alongside 10,800 matching speech tiles, compute, two-client restart after injected timeout and checked recognition | Recovery with active DMA, thermal limits under rendering load and live power transitions |
| [NPU](status/npu.md) | Resident inference during rendering, two-fetch Swish and multiply, backpressure and idle clock gating | Five speech transcripts differ from CPU. Qualify production graphs across fetches and recovery under load. Clock gating leaves the power domain on |
| [Driver timing](status/driver-realtime-audit.md) and [device classes](status/device-classes.md) | Owners handle requests, interrupts and deadlines. Class APIs cover selected device families. | Bound time in queues, distinguish wait timeout from device retirement and report failures to callers |
| [Buses and RTC](status/buses-rtc.md) | Internal UART loopback, SPI controller transfers, timer and converter observations | External UART and SPI peers, signal measurements and recovery with real sensors |
| [USB](status/usb.md) | USB0 exchange, host serial, keyboard and 1080p30 MJPEG capture. Host checks cover selection of identical serial devices. | Concurrent camera and control timing, removal under load and additional devices |
| [Storage](status/storage.md) | 200 MHz SDR104 reads on both ports, scoped writes, remount, recovery after two resets and card boot | Interrupted installation, updated filesystem behavior and longer service operation |
| [Wi-Fi and Bluetooth](status/radio.md) | WPA2, DHCP, TCP reconnect, LE, Classic and emulated voice during Wi-Fi uploads | External access-point loss, scan recovery under load, real headset capture and long sessions |
| [SSH and console](status/ssh.md) | Shell, exec, SFTP and application commands. Host tests cover USB reporting of listener startup and failure. | Test recovery through link changes and resource pressure |
| [Audio](status/audio.md) | Recorded PCM and Bluetooth voice captures. I2S0 internal loopback verified mono and stereo playback at 16 kHz. | Verify the last sample and clock timing externally. Microphone and physical headset remain open. |
| [Camera and ISP](status/camera-isp.md) | OV5640 and OV5647 paths have host coverage. USB camera results use a separate path. | Module control, real CSI frames, ISP output and safe buffer reuse |
| [Display and G2D](status/display-g2d.md) | HDMI disconnected detection, VE0 to G2D conversion of a saved JPEG, output-axis flips after a 90° rotation and exact YUYV scaling from 1080p and 160 × 120 to 224 × 224 on generated input | Live camera conversion, active HDMI flips and shutdown, DSI and DisplayPort integration and sinks |
| [Video](status/video.md) | Selected JPEG, H.264, HEVC and deinterlacing operations | More streams, error recovery and safe handoff between capture, codecs and consumers |
| [PCIe and NVMe](status/pcie.md) | 3-3 passed the supply check, locked the PHY and closed cleanly after a link timeout. Host tests verify lease retention after a failed stop | Link training with an endpoint, NVMe transfers and containment on failure |
| [Security](status/security.md) | Trusted EL1 application, stack guards, identity and bring-up entropy | Crypto Engine ownership and known answers, production entropy qualification |
| [Applications](status/application.md) and [QEMU boot](status/qemu-os-boot.md) | Integrated images, bench execution and modeled startup | Check the intended image, boot path and resources on the board |
| [Mimus](status/mimus.md) and [CPU corpus](status/mimus-cpu.md) | On a separate application branch, 260.504 s of speech took 6.456 s on CPU and 3.417 s with the NPU. All CPU and 27 of 32 NPU transcripts matched. Checked GPU recognition took 2.663 s on the 20.46 s clip. | The SDK reproduced all five differences. Improve quantized model parity and GPU throughput. Qualify live end-of-speech latency |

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
a 50 µs goal. The injected timeout
caught a peer completion pending. Recovery from a stalled GPU with active
DMA still needs proof.

**Sustained concurrency.** The [one-minute comparisons](status/latency.md#control-work-under-sustained-load)
on 3-1 met every GPADC0 read deadline with five streams and both queues
advancing. The [audited integer build](../apps/accel-overlap/README.md)
reduced CPU7 wake p99.99 from 23.042 to 19.292 µs. Skipping empty owner
queues measured 18.792 µs. The change in mean IRQ service was only
0.010 µs. All seven slowest wakes had already exceeded the 10 µs target
by the switch request. Compare the reader with and without its local
memory stream before changing the context switch. Keep the default
FP save without a linked exception audit. Physical GPIO timing remains open.

**Cooling under load.** With the [44 °C test trip](designs/concurrent-accel.md#passive-cooling-with-live-queues),
the GPU drained three jobs, the NPU kept working and both queues resumed
normal operation after the CPU recovered. The 125 ms log missed the trip.
Compare [cooling counters](designs/thermal-owner-events.md) with clock
readings. Production trips and critical retirement remain open.

**Integration.** Host and
emulator checks cover notification release, GPU and NPU submissions,
JPEG output metadata, camera frame loss, HDMI shutdown retries, a second
Wi-Fi loss before resume, DHCP withdrawal, I²C interrupt order and SD
transfer bounds. The cable-enabled `usb-webcam` image links. Rebuild
applications against the updated camera frame structure. Check control
timing and physical recovery separately. The [development review](reviews/development-flow.md)
explains coverage and reuse.

1. **Prepare the runner before any bench card write.** The daemon and client
   need the same [admission policy](board-runner.md). The host scratch
   registry needs the exact capacity in 512-byte sectors. Two independent
   read-only captures match the registered card IDs. Port 3-1 reported
   122,138,624 sectors in `1797185256246359072-42140fbf`. Port 3-3 reported
   61,067,264 in `1793677614855993008-f7a06712`. The saved CSD fields
   decode to those counts. [Storage records](evidence/storage.jsonl) ·
   [Backup and approval rules](goal.md)
2. **Qualify concurrent operation.** Start with the [1 kHz control task](status/usb.md#measuring-control-during-usb-camera-capture)
   and an undriven header pin 36. Use the idle case without a camera.
   With a webcam, run `camera` and then `decode`. The [saved frame checks](status/display-g2d.md#g2d)
   cover decoded planes, every scaled pixel and 60 conversions across a
   VE0 restart with G2D open. The decoder also rejected an incomplete
   frame without changing either output surface. Measure frame age and drops on the
   [live pipeline](reviews/robotics-and-inference.md#run-a-media-pipeline).
   Measure missed deadlines and physical GPIO timing. Keep submitted HDMI
   frames immutable through shutdown. Verify DMA retirement and the
   [halted readback rules](designs/failure-return.md) before trusting a snapshot.
3. **Test network recovery.** Set `SUNSTONE_MANAGEMENT=ssh` for a workload
   with cable setup and card-backed login. Use `usb` for cable setup alone.
   Both profiles are opt-in. Use USB `net` to distinguish address loss,
   a pending SSH listener and startup failure. Exercise AP loss and return.
   Named [headset discovery](designs/bluetooth-classic-api.md) works with
   the paired Mimus picker at `1d1b5624a` in host tests. Existing Mimus
   builds retain automatic connection. A real headset is still required.

[Precise waits](https://github.com/pedapudi/sunstoneos/issues/13) and
[joined NPU jobs](https://github.com/pedapudi/sunstoneos/issues/15) are closed.
[UART](https://github.com/pedapudi/sunstoneos/issues/14) still needs an external
loopback. [Tickless idle](https://github.com/pedapudi/sunstoneos/issues/16)
needs hardware residency and sustained timing evidence after the [matched timer comparison](status/latency.md#cpu0-one-shot-timer-wakes).
[Larger SD reads](https://github.com/pedapudi/sunstoneos/issues/17) passed
a read-only comparison on 3-1. Keep the 2,040-sector default. The
8,192-sector limit gained 2.5% throughput but required 3 MiB plus 4 KiB
more staging memory and raised the longest request from 11.936 to
46.039 ms. A [modeled stop](status/storage.md) during re-identification
or the final identity lookup retired the media without another read or
interrupt rearm. The owner keeps the earliest
observed stop deadline through interrupt masking, close and retention.
Verify physical DMA containment separately.

Follow the [landing workflow](landing.md) for integration. The
[development flow review](reviews/development-flow.md) explains how to
compare validation time, retained space and host writes. A reused image
keeps the revision that produced its bytes. The gate records the commit
it tested separately.
