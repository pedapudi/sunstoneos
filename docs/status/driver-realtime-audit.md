# Driver completion, CPU cost and idle wakeups

Native device owners use interrupts and explicit deadlines rather than tick
polling. Source inspection locates where requests block, copy buffers or
contend for CPU time, while physical latency, CPU occupancy and idle current
require hardware measurements.

## Capabilities

| Path | Implemented and host-checked scope | Board-demonstrated scope |
| --- | --- | --- |
| USB0 device transport | [usb0-wait.h](../../apps/os/usb0-wait.h) masks INTID 188 in the ISR, drains endpoints in task context and sleeps on interrupts, reply notifications or deadlines. | [USB status](usb.md) records a PIO exchange and clean return on the retired takeover path. Current interrupt delivery and reply timing still need measurement. |
| USB host | [board_host_task](../../apps/os/client.c#L733) advances xHCI, dispatches class work and waits on interrupts, requests and deadlines. Host models cover ready-step and event waits. | Full-speed serial, keyboard events, 1080p30 MJPEG capture and webcam reconnect passed in returning runs. Serial receive gaps measured 473 µs p50 and 1,943 µs p95 at 40 µs xHCI moderation ([USB status](usb.md)). |
| JPEG decoder and G2D | Owners run open and submit. JPEG waits on INTID 81 and publishes packed pixels after draining. G2D waits on INTID 83 and writes the application's mapped output ([decoder](../video-decode-os.md), [G2D](../g2d-os.md)). | JPEG decoded 64 exact 48×32 frames on one open (warm medians 12.8 µs trigger-to-IRQ and 343.8 µs submit-to-publication). G2D has finite fill, copy, rotate and format-conversion records ([video](video.md), [G2D](display-g2d.md)). |
| NPU, GPU, thermal and SD | Owner notifications replace periodic idle rechecks. SD0 uses INTID 193 after open, yielding during card identification and sleeping for explicit holds. | Finite NPU recognition, GPU lifecycle, thermal capture and read-only SD loads passed. Staged port 3-3 card boot identified its card 157 ms after open started (`1797811663189660166-e312c061`). Separate records cover SDR104 reads and scratch writes ([NPU](../evidence/npu-owner-events.jsonl), [GPU](../evidence/gpu-owner-events.jsonl), [thermal](../evidence/thermal-owner-events.jsonl), [SD owner](../evidence/sd-owner-events.jsonl), [radio](../evidence/radio.jsonl), [storage](storage.md)). |
| DMA0 and audio | The DMA0 ISR masks INTID 143 and notifies its owner, which verifies completion, drains and synchronizes cache before publishing success. Host checks cover DMA and I2S waits. | Standalone I2S0 loopback and finite OS capture from a biased input passed. Current DMA0 RAM-copy authority, capture and timing still need qualification ([DMA](memory-dma.md#dma), [audio](audio.md)). |
| HDMI and cryptographic engine | [display.c](../../apps/os/display.c) waits for vertical blank to confirm flips. [ce.c](../../apps/os/ce.c) waits on INTID 200 and limits cache maintenance to each task's input and output spans. | Sink output, flip timing, engine completion and retirement within the admitted security profile remain open ([display](display-g2d.md), [security](security.md)). |

## Open work

1. **Bound USB host work under camera load.** The USB host owner runs in the
   [elastic A55 pool](../designs/service-placement.md) with its interrupt on
   CPU0. At 40 µs moderation, a 1080p30 camera stream spent about 80 µs per
   owner pass on 125 µs completions while sharing CPU0 with PMIC service,
   leaving 1,019 ms without PMIC progress. Use the passing 1 ms moderation
   setting for the next concurrent camera and periodic control test, measuring
   owner CPU time, longest runnable interval, PMIC progress and control
   completion tails (both percentiles and maxima across a load step) before
   tuning priority or moderation ([USB records](../evidence/usb.jsonl),
   [event drain](../../drivers/usb/a733_xhci.c#L1960), [latency](latency.md)).
2. **Bound USB serial transmit queuing for control traffic.** Each serial port
   now owns a separate transmit slot in [usb-service.c](../../apps/os/usb-service.c)
   and per-port `write_sequence` tracking in
   [os_usb_serial_native_write](../../drivers/usb/host/serial-native.c#L184),
   holding one in-flight write per port until the caller reaps the result. If a
   single port needs pipelined control writes, add a bounded per-endpoint queue
   that retains each loan through completion or cancellation, and measure
   submission, completion and notification separately during camera load.
3. **Measure UVC-to-VE0 decode before changing buffer ownership.** UVC
   publishes frame slices by token, and the [webcam path](usb.md#measuring-control-during-usb-camera-capture)
   gathers a frame into an application buffer before submitting it to
   [video_decode.c](../../apps/os/video_decode.c), which copies compressed
   input into its guarded buffer and copies packed planes out. Measure gather
   time, decoder owner time, publication and release on hardware before adding
   a direct single-gather path.
4. **Qualify USB0 and DMA0 interrupt paths and idle residency.** Measure USB0
   interrupt and reply timing, qualify DMA0 under nonsecure authority against
   the 25 µs maximum masked-region and 250 µs delivery targets, and exercise
   the audio owner with an admitted source. Measure idle wakeups, WFI residency
   and board current separately from finite transfers. Track other owners in
   [SD](storage.md), [network](../designs/network-owner-events.md),
   [headset](../designs/bluetooth-uart-events.md), [SPI](buses-rtc.md#spi),
   [PCIe](pcie.md) and [camera](camera-isp.md).

## Evidence

[driver-realtime-audit.jsonl](../evidence/driver-realtime-audit.jsonl) retains
the earlier source counts and host checks (including retired tick-paced G2D,
display replay and whole-buffer cipher counts, plus an unrun comparative
proposal). Refer to the current subsystem files linked above for active board
evidence.
