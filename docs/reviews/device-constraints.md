# Device limits and remaining hardware checks

These limits summarize current software interface boundaries verified by host
models. Physical timing, electrical levels and recovery still require board
hardware.

## Storage and resource ownership

- **FAT32 ([sd-card.md](../sd-card.md)).** Bench images reserve real short
  names before generating aliases and reject names differing only by ASCII
  case. Both the OS and image builder cap directory depth below 256 so dirty
  recovery can track every parent directory.
- **Card installation ([boot-slots.md](../boot-slots.md)).** Admits at most 16
  file and boot records combined, hashes reads through the 2 MiB buffer, and
  stops mismatches within 128 KiB.
- **Shared buses.** [GPIO and PWM](../designs/header-gpio-pwm.md),
  [UART](../uart.md) and [I2C](../../include/sunstone_i2c.h) allow repeated
  opens with identical settings and reject conflicting ones.
  [ADXL345](../../sdk/adxl345/README.md) reclaims previously closed resources.
  Callers still coordinate concurrent access until close.

## Networking and removable devices

- **Wi-Fi and Bluetooth ([radio status](../status/radio.md)).** Wi-Fi retries
  failed saved profiles separately (physical SSH check after fallback remains
  open). Bluetooth pairing accepts 16-bit service UUIDs such as `0x1812`.
- **USB Ethernet ([USB status](../status/usb.md)).** An image selects either
  CDC ECM or Wi-Fi as its lwIP link. Replug DHCP recovery and separate lease
  versus listener inspection (`net`) remain open on hardware.
- **USB host ([usb2-host.md](../usb2-host.md)).** Accounts for hub ports and
  negotiated current budgets, accepts full-speed storage and ECM endpoints,
  requires configuration value 1 to work first, and lets a keyboard coexist
  with unsupported uncompressed video. Mixed-device traffic and full-speed
  unplug recovery remain open on hardware.

## Compute, media and control

- **GPU and NPU.** [GPU peers](../designs/app-abi.md#trusted-gpu-peers-share-the-applications-gpu-context)
  run on distinct cores outside the main affinity and real-time partition.
  [NPU submissions](../../include/sunstone_npu_queue.h) separate invalid
  arguments from ring backpressure under the one-second job bound.
- **Audio and video.** [I2S capture](../i2s.md) accepts periods in eight-word
  DMA bursts (160 bytes = 5 ms at 16 kHz mono 16-bit. Measure load overruns
  before selecting short periods). [H.264 encode](../../include/sunstone_video_encode.h)
  copies byte-granular output from an internal ring, while inputs and JPEG
  outputs still require page-aligned DMA buffers.
- **Camera and HDMI.** [OV5640](../camera.md) exposure rounds to sensor lines
  (verify against live timestamps on an OV5640). [HDMI](../../apps/os/display.c)
  reads advertised Extended Display Identification Data (EDID) extensions under
  one deadline and rejects partial reads (verify with a sink exceeding four
  blocks).
- **Header GPIO and CAN.** [Header routes](../pins.md) expose GPIO on banks B,
  D, E and L, with edge interrupts on bank D only. Verify UART6 on pins 24/23
  with SPI3 released, and verify [MCP2515](../can.md) 800 kbit/s timing with a
  16 MHz module and peer.
