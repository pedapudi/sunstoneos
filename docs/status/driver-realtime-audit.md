# Driver completion, CPU cost and idle wakeups

Native owners use interrupts and deadline waits for several device paths.
Source inspection identifies where a request can wait, copy data or hold up
other work. A source count or host model cannot establish physical latency,
CPU occupancy or idle current.

## Capabilities

| Path | Implemented and host-checked scope | Board-demonstrated scope |
| --- | --- | --- |
| USB0 device transport | [The native owner](../../apps/os/usb0-wait.h) masks INTID 188 on entry, handles endpoint status in task context and waits for the interrupt, reply notification or deadline. | [USB status](usb.md) records a PIO exchange and clean return with the retired takeover path. Current interrupt delivery and reply timing need a targeted measurement. |
| USB host | [The host owner](../../apps/os/client.c#L704) advances xHCI, dispatches class work and waits for interrupts, requests and deadlines. Host models exercise the ready-step and event waits. | One full-speed serial peripheral, keyboard events, 1080p30 MJPEG streaming and webcam reconnection passed in returning runs. Serial application-observed receive gaps were 473 µs p50 and 1,943 µs p95 with 40 µs xHCI moderation. [USB status](usb.md) |
| JPEG decoder and G2D | Open or submit runs on the owner. The decoder waits on INTID 81 and publishes packed pixels after draining. G2D waits on INTID 83 and writes the application's mapped output. [Decoder](../video-decode-os.md) · [G2D](../g2d-os.md) | JPEG decoded 64 exact 48-by-32 frames on one open. Warm medians were 12.8 µs from trigger to interrupt and 343.8 µs from submission to pixel publication. G2D has finite fill, copy, rotate and format conversion records. [Video](video.md) · [G2D](display-g2d.md) |
| NPU, GPU, thermal and SD | Owner notifications replace periodic idle rechecks in the audited compositions. SD0 uses INTID 193 after open. During card identification the owner yields while commands advance and sleeps for explicit timing holds. | Finite NPU recognition, GPU lifecycle, thermal capture and read-only SD load passed in the owner records. The staged port 3-3 boot identified its card 157 ms after open started. Separate SD records cover SDR104 reads and scratch-card writes. [NPU](../evidence/npu-owner-events.jsonl) · [GPU](../evidence/gpu-owner-events.jsonl) · [Thermal](../evidence/thermal-owner-events.jsonl) · [SD owner](../evidence/sd-owner-events.jsonl) · [Card boot timing](../evidence/radio.jsonl) (`1797811663189660166-e312c061`) · [Storage](storage.md) |
| DMA0 and audio | The DMA0 ISR masks INTID 143 and notifies its owner. The owner verifies completion, drains and synchronizes memory before publishing success. Host checks exercise DMA and I2S waits. | Standalone I2S0 loopback and a finite OS capture from a biased input passed in their respective images. Current DMA0 RAM-copy authority, capture and completion timing need qualification. [DMA](memory-dma.md#dma) · [Audio](audio.md) |
| HDMI and cryptographic engine | The native display owner waits for vertical blank to observe flip completion. The cryptographic engine owner waits on INTID 200 and limits cipher input and output cache maintenance to the spans used by each task. [Display](../../apps/os/display.c) · [Cryptographic engine](../../apps/os/ce.c) | Qualify sink output and flip timing, and engine completion and retirement within the admitted security profile. [Display](display-g2d.md) · [Security](security.md) |

## Open work

1. Bound USB host work under camera load. The host owner now runs in the
   [elastic A55 pool](../designs/service-placement.md) with its interrupt on CPU0.
   At 40 µs interrupt
   moderation, one 1080p30 camera run spent about 80 µs per owner pass on
   125 µs completions. The higher-priority USB2 owner and the PMIC owner shared
   CPU0. The supervisor reported 1,019 ms without PMIC progress. The 1 ms
   camera moderation setting has passing stream records. Use it for the next
   concurrent camera and periodic control workload. Measure USB owner CPU
   time, its longest runnable interval, PMIC progress and sensor-to-control
   completion tails before changing priority or moderation. Include a load
   transition and report maxima alongside percentiles. Keep ring advancement
   tied to actual event consumption. [USB records](../evidence/usb.jsonl) ·
   [Event drain](../../drivers/usb/a733_xhci.c#L1942) ·
   [Scheduler latency](latency.md)
2. Shorten and bound USB serial transmit ownership for control traffic. The
   application mailbox has one shared transmit slot and keeps it until the
   caller reaps the result. The native driver also retains one transfer across
   all ports. Use a privileged submission that validates and claims the caller
   range before acceptance. Claim the request atomically before publishing
   its sequence and payload if multiple tasks can submit. Where a stream needs concurrent writes, give the
   endpoint a bounded queue and retain each loan through completion or verified
   cancellation. Measure submission, completion and application notification
   separately with a serial peripheral during the camera workload. [Mailbox](../../apps/os/usb-service.c#L344) ·
   [Native transmit](../../drivers/usb/host/serial-native.c#L147)
3. Exercise UVC-to-VE0 decode on the board before changing buffer ownership.
   UVC publishes a token for the frame slices. The run-time decoder accepts a
   contiguous JPEG range, copies compressed input to its guarded buffer and
   copies packed planes out after completion. The [webcam application](usb.md#measuring-control-during-usb-camera-capture)
   gathers a frame into a declared buffer and releases the token before
   submitting the JPEG. Measure gather time, decoder owner
   time, pixel publication and frame release. If the gather is material,
   connect the pin to a single gather into the decoder's admitted input and
   release it after the last read. [UVC lease](../../apps/os/usb-service.c#L324) ·
   [Decoder copy](../../apps/os/video_decode.c#L478)
4. Qualify the USB0 interrupt and application reply path, and the current DMA0
   interrupt and deadline path once nonsecure DMA authority is established.
   Check the 25 µs maximum masked-region and 250 µs delivery targets for DMA,
   then exercise the current audio owner with an admitted source. Measure
   idle wakes, residence in the CPU's wait-for-interrupt state and board current separately from finite transfers.
   Use each subsystem's own evidence for [SD](storage.md), [network](../designs/network-owner-events.md),
   [headset](../designs/bluetooth-uart-events.md), [SPI](buses-rtc.md#spi),
   [PCIe](pcie.md) and [camera](camera-isp.md).

## Evidence

The [audit records](../evidence/driver-realtime-audit.jsonl) preserve source
counts and host checks for their recorded paths. The tick-paced G2D readout,
display replay and whole-buffer cipher counts describe the audited
implementations in those records. Use the linked current native paths and
board records above for present behavior. The proposed comparative board run
in this audit's evidence has no result.

<!-- evidence-table:begin -->
4 records in `docs/evidence/driver-realtime-audit.jsonl`; run `tools/evidence.py sync` to regenerate this table.

| Entry or record | Date | Port | Image | Outcome | Verdict | Measurements |
| --- | --- | --- | --- | --- | --- | --- |
| `driver-realtime-audit-board-comparisons` | 2026-11-01 |  | `` | not-run | inconclusive |  |
| `driver-realtime-audit-host-checks` | 2026-11-01 |  | `` | not-run | passed | jpeg_completion_delay_a 1 µs, jpeg_completion_delay_b 17 µs, jpeg_completion_delay_c 2000 µs, usb_reset_stale 3 ms, usb_run_stale 2 ms, usb_command_record_delay 4.5 ms, usb_transfer_record_delay 3.5 ms, usb_build_peak_rss 143548 KiB, jpeg_check_peak_rss 112532 KiB, host_available_memory 114 GiB, host_memory_reserve 32 GiB, integration_gate_duration 20.89 s, integration_gate_peak_rss 142584 KiB |
| `driver-realtime-audit-other-families` | 2026-11-01 |  | `` | not-run | inconclusive |  |
| `driver-realtime-audit-ranked-findings` | 2026-11-01 |  | `` | not-run | passed | jpeg_ready_programming_writes 659 writes, jpeg_one_tick_sleep_estimate 659 ms, usb_startup_sleeps_control 19 sleeps, usb_ready_step_sleeps_control 14 sleeps, usb_ready_passes_before_wait 32 passes, usb_retry 50 µs, usb0_active_poll 200 µs, sd_pio_ceiling 512000 bytes/s, display_table_words_per_walk 8192 words, display_cpu_pages_checked 1810 pages, display_translations 3620 translations, display_walks_before 13 walks, display_walks_after 3 walks, g2d_copy_per_tick 32 KiB, g2d_guard_scan_per_chunk 48 KiB, g2d_720p_copy_wakes 113 wakes, g2d_720p_guard_reads 5.3 MiB, ce_aes16_cache_range 7872 bytes, ce_aes16_ratio 492 x, ce_random32_cache_range 2560 bytes, dma_masked_region_target 25 µs, dma_delivery_target 250 µs |
<!-- evidence-table:end -->
