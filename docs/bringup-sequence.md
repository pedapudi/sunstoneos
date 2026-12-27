# Hardware bring-up and performance sequencing

Bring-up proceeds in layers so that lower-level safety and resource sharing
are settled before individual device drivers depend on them. Recovery and
write protection come first, shared platform services come second, device
drivers follow their hardware dependencies, and performance optimization
follows functional parity. The [inventory](hardware.md) lists all onboard
hardware, the [handoff](handoff.md) links each subsystem to current evidence,
and the [engineering review](reviews/robotics-and-inference.md) identifies
where remaining defects affect robotics and inference workloads.

## Recovery gates persistent writes and the UFS probe

Before launching an image on a physical board, check live board identity,
per-port ownership, and the recovery record through the
[board runner](board-runner.md). After a transport failure, preserve the
evidence and complete the recovery procedure for that instance before
reusing the board. A cached USB descriptor alone cannot prove that the boot
ROM (read-only memory) is responsive. Because a microSD card can start an OS
image automatically on power-up, read [boot selection](designs/card-boot.md)
and [physical recovery](board-wiring.md) before relying on a power cycle.

Keep persistent writes inside [approved targets](goal.md#preserve-recovery-and-storage) and the
[Secure Digital (SD) write fence](sd-card.md). Verify card identity, backup
status, and the target partition or boot slot before writing, and keep a
working fallback boot slot during updates. A Non-Volatile Memory Express
(NVMe) drive requires explicit designation as scratch storage before any
write. Neither current board has populated embedded MultiMediaCard (eMMC) or
Universal Flash Storage (UFS) media. The experimental UFS probe stalled
without returning through the CPU secure timer, so keep
`SUNSTONE_EXPERIMENTAL_UFS=OFF` until its failure and recovery path are
resolved.

## Shared platform services enable device drivers

Each device driver builds on four shared platform guarantees.

1. Establish which owner controls the pins, clocks, reset, power domain, and
   interrupt line. Check shared voltage rails and multiplexed pin routes
   before changing any hardware state.
2. Reserve memory, verify the device's direct memory access (DMA) address
   width, create required mappings, and transfer CPU cache ownership. Retain
   every buffer until the last hardware user retires, because a timed-out
   wait can still leave a transfer active in hardware.
3. Bound execution time on each service task. When a deadline is missed,
   measure request queue wait, hardware service time, and notification delay
   separately, and test across load transitions to expose priority and
   queueing bottlenecks.
4. On shutdown, close admission, retire active requests, and confirm that
   both device and CPU writers have stopped before freeing memory. If
   containment fails, retain the fault record and memory leases, and verify
   recovery before reusing the device.

## Device work follows its dependencies

Independent device paths can advance in parallel alongside the shared work
above. Run a physical board test when it resolves a question that code
review or a host model cannot answer.

| Path | Next useful result | Dependency |
| --- | --- | --- |
| [CPU](status/scheduler.md) and [buses](status/buses-rtc.md) | Time a sensor read through a task wake to an actuator update during camera traffic | Single-consumer Inter-Integrated Circuit (I2C) completion, a declared control core, routed sensor, and observable output |
| [GPU](status/gpu.md) and [NPU](status/npu.md) | Keep outputs correct across queue pressure, clock transitions, and local recovery | Buffer lifetime, shared memory bandwidth, and [thermal policy](status/power-thermal.md) |
| [USB camera](status/usb.md), [codecs](status/video.md) and [G2D](status/display-g2d.md) | Recycle frames from capture through inference under overload and unplug | Bounded USB work, downstream completion, and confirmed DMA stop for the 2D graphics accelerator (G2D) and codecs |
| [MIPI camera](status/camera-isp.md) and [display](status/display-g2d.md) | Capture real pixels, verify scanout, and retire active buffers | CAM1 uses OV5647. OV5640, a selected panel and HDMI output need their respective hardware. DisplayPort also needs Type-C negotiation and physical layer (PHY) ownership |
| [Radio](status/radio.md), [audio](status/audio.md) and [SSH](status/ssh.md) | Rejoin after an access point disappears while preserving local operation | Explicit reconnect and socket state. Real headset and Inter-IC Sound (I2S) microphone for live audio |
| [Storage](status/storage.md) and [boot](designs/card-boot.md) | Confirm independent startup on port 3-1 and fallback after interrupted installation | Approved card identity and target, retained boot result, and recovery access |
| [PCIe](status/pcie.md), [security](status/security.md) and [management processor](status/power-thermal.md#management-processor) | Prove endpoint retirement, accelerator ownership, and firmware handover separately | A Peripheral Component Interconnect Express (PCIe) endpoint, exclusive resources for the Crypto Engine (CE), and a defined handoff with the E902 always-on management core |

## Functional coverage precedes performance optimization

During bring-up, use timing measurements to confirm that a driver meets its
deadline, keeps up with its input rate, and avoids starving other services.
Defer deeper performance tuning until normal operation, fault handling, and
recovery all work. Reuse [existing evidence](validation.md) whenever the
relevant source and build inputs are unchanged. External neural processing
unit (NPU) compilation tools remain acceptable during bring-up, and
[Issue 12](https://github.com/pedapudi/sunstoneos/issues/12) tracks native
toolchain work for later.

The [Mimus speech-recognition goal](goal.md#run-mimus) budgets 500 ms to turn 10 s of
pulse-code modulation (PCM) audio into formatted text with a warm model
(0.05× audio duration), including feature extraction, inference, decoding,
punctuation, data transfers, and synchronization. The 0.01× stretch target
budgets 100 ms. Model loading, cold startup, and live end-of-speech latency
are reported separately. Current [board results](status/mimus.md) include a
20.46 s recording processed in 596.074 ms with eight CPU workers and
250.843 ms with NPU assistance. Those measurements apply to their recorded
inputs and source revisions. Confirm output parity with the CPU reference
before comparing timings on new inputs or code revisions.
