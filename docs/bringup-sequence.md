# Hardware bring-up and performance sequencing

The [inventory](hardware.md) covers the whole board. The [handoff](handoff.md)
links each function to current evidence. The [engineering review](reviews/robotics-and-inference.md)
explains where outstanding defects would affect a robot or an inference application.

## Recovery gates persistent writes and the UFS probe

Check live identity, port ownership and the recovery record with the
[board runner](board-runner.md) before launch. After a transport failure,
preserve the result and follow the recovery procedure for that instance.
A USB descriptor alone cannot establish that the ROM is ready. A card can
now start an OS on power-up. See [boot selection](designs/card-boot.md) and
[physical recovery](board-wiring.md) before relying on a power cycle.

Keep writes inside [approved targets](goal.md) and the [SD write fence](sd-card.md).
Check the card identity, backup and selected partition or boot slot before
a write. Keep a bootable fallback during updates. An NVMe device must be
designated as scratch storage before writes. Neither board has eMMC or UFS.
The UFS probe stalled without returning through the CPU secure timer.
Keep `SUNSTONE_EXPERIMENTAL_UFS=OFF` until its failure and recovery are understood.

## Shared platform services enable device drivers

1. Establish which owner controls the pins, clocks, reset, power domain and
   interrupt. Check shared rails and multiplexed routes before a transition.
2. Reserve memory, check the device's address width, establish mappings and
   transfer cache ownership. Retain every buffer until the last hardware user
   retires. A timed-out wait can leave a transfer active.
3. Bound work on each service task. Measure request wait, device time and
   notification delay separately when a deadline is missed. Include a load
   transition to expose priority and queueing problems.
4. On stop, close admission, retire requests and prove that device and CPU
   writers have stopped before freeing memory. Retain the fault and resources
   if containment fails. Verify recovery before reusing the device.

## Device work follows its dependencies

Independent work can proceed alongside the shared changes above. Select a
board run when it can answer a question that code review or a model cannot.

| Path | Next useful result | Dependency |
| --- | --- | --- |
| [CPU](status/scheduler.md) and [buses](status/buses-rtc.md) | Time a sensor read through a task wake to an actuator update during camera traffic | Single-consumer I2C completion, a declared control core, routed sensor and observable output |
| [GPU](status/gpu.md) and [NPU](status/npu.md) | Keep outputs correct across queue pressure, clock transitions and local recovery | Buffer lifetime, shared memory bandwidth and [thermal policy](status/power-thermal.md) |
| [USB camera](status/usb.md), [codecs](status/video.md) and [G2D](status/display-g2d.md) | Recycle frames from capture through inference under overload and unplug | Bounded USB work, downstream completion and confirmed DMA stop |
| [MIPI camera](status/camera-isp.md) and [display](status/display-g2d.md) | Capture real pixels, verify scanout and retire active buffers | OV5640 module, selected panel or HDMI sink. DisplayPort also needs Type-C negotiation and PHY ownership |
| [Radio](status/radio.md), [audio](status/audio.md) and [SSH](status/ssh.md) | Rejoin after an access point disappears while preserving local operation | Explicit reconnect and socket state. Real headset and I2S microphone for live audio |
| [Storage](status/storage.md) and [boot](designs/card-boot.md) | Confirm independent startup on port 3-1 and fallback after interrupted installation | Approved card identity and target, retained boot result and recovery access |
| [PCIe](status/pcie.md), [security](status/security.md) and [management processor](status/power-thermal.md#management-processor) | Prove endpoint retirement, accelerator ownership and firmware handover separately | An endpoint for PCIe, exclusive resources for CE and a defined E902 handoff |

## Functional coverage precedes performance optimization

Use performance measurements to decide whether a function meets its deadline,
sustains the input rate or starves another service. Tune further once the
operation, fault path and recovery work. Reuse [existing evidence](validation.md)
when the relevant inputs are unchanged. External NPU tools can remain during
bring-up. [Issue 12](https://github.com/pedapudi/sunstoneos/issues/12)
tracks the later toolchain work.

The [Mimus goal](goal.md) allows 500 ms to turn ten seconds of available PCM
into formatted text with a warm model. Include features, inference, decoding,
punctuation, transfers and synchronization. The 0.01× stretch goal would
allow 100 ms. Report model preparation, cold startup and live end-of-speech
latency separately. [Board results](status/mimus.md) include a 20.46 s
recording processed in 596.074 ms with eight CPU workers and 250.843 ms
with NPU assistance. The results cover those inputs and source revisions.
Check output parity before comparing timings on new ones.
