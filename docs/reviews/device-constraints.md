# Limits that depend on the application or the bench

Review of the December 23 tree at `0941355d3`. The [USB2 host](../usb2-host.md#bus-powered-hubs-stay-within-the-upstream-current-budget)
now budgets from the active supply and each hub's declared layout. The findings
below remain open. They come from code inspection unless a check is described.

## Fix correctness first

| Where | What can go wrong | Smallest useful change |
| --- | --- | --- |
| [FAT image builder](../../tools/fat32_image.py) and [lookup](../../drivers/storage/fat32_rw.c) | In sorted order, the builder generates `ABCDEF~1.BIN` for `ABCDEFGHI.BIN` before it sees a file actually named `ABCDEF~1.BIN`. I reproduced the alias collision in memory. Lookup can select the first entry. | Reserve real 8.3 names case-insensitively before generating aliases. Read back distinct contents through both names. |
| [FAT recovery](../../drivers/storage/fat32_rw.c) | Path traversal and directory creation can go deeper than the 256-level recovery stack. After an unclean shutdown a tree the OS accepted can prevent recovery. | Give creation, moves and recovery the same depth guarantee. Account for descendants of moved directories and keep recovery memory bounded. |
| [GPIO and PWM](../../apps/os/hio.c), [UART](../../apps/os/serial.c) and [I²C](../../apps/os/i2c.c) | Reopening an active resource can report success while retaining another configuration. A timed output can return to an unexpected idle level. | Accept an identical reopen and reject conflicts before touching hardware. Ensure a failed open cannot cause a library to close someone else's lease. |
| [Wi-Fi profiles](../../apps/os/wifi_card.c) and [radio owner](../../apps/os/board-radio.c) | A visible preferred network with stale credentials can win every rescan. Even with a second usable network the board can stay unreachable over SSH. | Apply the retry delay to the failed profile. Keep backoff when none are eligible. Verify a fresh SSH command through the alternative network. |

## Remove restrictions at the layer that imposed them

| Area | Finding and next step |
| --- | --- |
| [H.264](../../apps/os/video_encode.c) | Output is copied from a private ring. Relax the page constraints on the caller's destination. Try a 5,000-byte buffer and keep length, lifetime and DMA checks where the hardware actually accesses memory. JPEG uses a different path. |
| [Audio periods](../../include/sunstone_audio_stream.h) | The [stream owner](../../apps/os/audio.c) uses 4,096 bytes per period. That is 128 ms for mono 16-bit audio at 16 kHz. Let callers choose a smaller aligned period within the DMA and cache requirements. |
| [Camera timing](../../apps/os/camera.c) | The service accepts only a default interval for the OV5640. Derive representable intervals from the [sensor's line timing](../../drivers/camera/ov5640.c) and report the actual interval. Keep other sensors independent. |
| [Display discovery](../../apps/os/display.c) | Reading only four EDID blocks can silently omit modes or link restrictions. Process advertised extensions within a time budget or report incomplete data. Keep the transmitter's clock limits. |
| [CPU placement](../../apps/os/application.c) and [GPU peers](../../apps/os/gpu-share.c) | A main thread allowed on several cores gets an empty worker mask even when other cores are free. Compute eligible workers outside its affinity, excluding reserved cores and earlier peers. |
| [NPU submissions](../../runtime/npu_app_queue.c) | A timeout above one second looks like queue backpressure. Give an invalid request a distinct result and document any required bound. Preserve bounded stop and recovery. |
| [USB enumeration](../../drivers/usb/a733_xhci_tinyusb.c) | A device advertising multiple configurations is refused even when the first is usable. A valid but unsupported video interface can hide usable audio or HID siblings. Validate the selected configuration and isolate unsupported interfaces while still rejecting malformed descriptors. |
| [USB storage](../../drivers/usb/a733_xhci_tinyusb.c) and [Ethernet](../../drivers/usb/host/ecm.c) | Class admission assumes high or SuperSpeed bulk endpoints. Check full-speed support end to end using the [controller's](../../drivers/usb/a733_xhci.c) packet rules before relaxing class checks. |
| [Network startup](../../apps/os/board-radio.c) | Opening a socket starts Wi-Fi even when the intended link is Ethernet. Let the selected interface start through the existing lwIP owner. |
| [Bluetooth settings](../../apps/os/ssh-bluetooth-settings.c) | The pairing parser requires a 128-bit UUID. The [Bluetooth service](../../apps/os/bluetooth.c) also accepts 16-bit identifiers. Accept both forms in the console. |
| [CAN timing](../../drivers/can/mcp2515.c) | A 16 MHz oscillator gets only 16 or 8 time quanta per bit. At 800 kbit/s the exact solution uses 10 and a prescaler of one. Derive valid divisions while respecting segment widths and the chip's rate limit. |
| [Header pins](../../apps/os/hio.c) and [UART6](../../drivers/board/orangepi_zero3w.c) | A bank-D interrupt restriction also excludes plain GPIO elsewhere. UART6 exposes only loopback. Verify the [header routes](../pins.md) and voltage domains, then admit plain I/O separately from interrupts. Keep the SPI3 pin lease exclusive. |
| [Card installer](../../apps/card-install/main.c) and [packager](../../apps/os/card.py) | The installer splits reads again above the [SD owner](../../apps/os/sd_owner.c). The packager can exceed the loader's 16-result capacity. Remove duplicate read splitting where the owner covers it and reject oversize packages before installation. Preserve write fences. |

Do not turn these examples into new limits. The physical checks that matter
are the ones the host cannot resolve, such as pin routing, sensor timing and
actual power delivery. A descriptor, a negotiated current and a measured load
answer different questions.
