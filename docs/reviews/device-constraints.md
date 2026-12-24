# Device limits and remaining hardware checks

These limits describe the software interfaces. Host models can verify selection,
buffer bounds and recovery decisions. Physical timing and signal quality require
the corresponding hardware.

## Storage and resource ownership

- [FAT32](../sd-card.md) reserves real short names before assigning aliases
  in a bench image. The image builder rejects names that differ only by ASCII
  case. The OS and builder accept files under 256 directories and refuse a
  deeper directory because dirty recovery must remember every parent.
- [Card installation](../boot-slots.md) admits 16 file and boot records
  combined. Digest reads use the existing 2 MiB buffer. The SD owner chooses
  command sizes. Comparisons stop within 128 KiB of a mismatch.
- [GPIO and PWM](../designs/header-gpio-pwm.md), [UART](../uart.md) and
  [I²C](../../include/sunstone_i2c.h) accept repeated opens with the same
  settings and reject conflicts. The [ADXL345](../../sdk/adxl345/README.md)
  claims previously closed resources. Callers still coordinate access until close.

## Networking and removable devices

- [Wi-Fi](../status/radio.md) retries failed profiles separately. Verify a
  fresh SSH command after joining an alternative saved network. Bluetooth
  pairing accepts short service identifiers such as `0x1812`.
- [USB Ethernet](../status/usb.md) can own the socket queue and DHCP instead
  of Wi-Fi. The image selects one link. Verify the same adapter after replug
  and check the lease separately from listener state with `net`.
- The [USB host](../usb2-host.md) accounts for hub sockets and built-in
  devices using the declared layout and negotiated supply. It accepts
  full-speed storage and ECM endpoints. Devices may advertise additional
  configurations. The first must work with configuration value 1. Valid
  unsupported uncompressed video can coexist with a usable keyboard.
  Physical mixed-device traffic and full-speed recovery remain open.

## Compute, media and control

- [GPU peers](../designs/app-abi.md#trusted-gpu-peers-share-the-applications-gpu-context)
  use distinct cores outside the main affinity and the real-time partition.
  [NPU submissions](../../include/sunstone_npu_queue.h) distinguish invalid
  arguments from backpressure. The one-second execution bound still applies.
- [I²S capture](../i2s.md) accepts periods in eight-word DMA bursts. A
  160-byte period is 5 ms at 16 kHz, mono, 16-bit. Measure overruns under
  load before choosing a low-latency period. [H.264](../../include/sunstone_video_encode.h)
  accepts byte-granular copied output. DMA alignment still applies to inputs
  and JPEG output.
- [OV5640](../camera.md) timing rounds to the nearest sensor line. Check
  the programmed interval against captured timestamps on that sensor.
  [HDMI](../../apps/os/display.c) reads advertised EDID extensions under
  a shared deadline and rejects incomplete results. Verify with a monitor
  whose timing or clock limit occurs after the fourth block.
- [Header routes](../pins.md) allow ordinary GPIO on banks B, D, E and L.
  Only bank D has edge interrupts. Verify UART6 on pins 24 and 23 with
  SPI3 released. [MCP2515](../can.md) timing uses exact clock divisions
  within the controller limits. Verify 800 kbit/s with a 16 MHz module and peer.
