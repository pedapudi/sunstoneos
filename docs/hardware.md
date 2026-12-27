# Hardware support inventory

This inventory covers usable onboard hardware independently of application
requirements. The [subsystem files](handoff.md#subsystem-status) hold present status, evidence
and remaining work, and `docs/evidence/` holds the board results as
[records](evidence.md). Update those files when support changes.

The [A733 device tree and datasheet](reference-index.md) define the SoC
inventory. The [V1.2 schematic](board-wiring.md) defines routed functions.
Neither current board has populated eMMC or UFS. The [storage rules](goal.md#preserve-recovery-and-storage) and
[card write fence](sd-card.md) limit changes to approved targets. Confirm board revision and
other optional population before assigning physical qualification.

**No row is fully qualified across its required functions.**
A board-qualified scope in a subsystem file applies only to the stated image,
inputs, operation and cleanup. It does not qualify the entire inventory row.
An implementation or a host model alone establishes no physical operation.

| Hardware | Required functions and application interface | Dependencies and physical checks |
| --- | --- | --- |
| Boot ROM and boot firmware | Recovery, image loading, repeatable boot | ROM selection, DRAM initialization, slot validation, recovery and rollback. [Card boot](designs/card-boot.md) · [Evidence](status/storage.md) |
| CPU cores | AArch64 tasks on all six A55 and two A76 cores; floating-point/vector context | Secondary startup, coherent memory, interrupt routing, affinity; [State](status/cpu.md) |
| DDR and CPU memory management | Usable RAM, permissions, cache policy, allocation | Discover actual RAM; reserve boot firmware; test address boundaries; [State](status/memory-dma.md) |
| Interrupt controller and timers | Interrupt dispatch, local one-shot timers, monotonic time, task deadlines | GICv3 distributor and redistributors, per-core timers and wake latency. [Scheduler](status/scheduler.md) · [Latency](status/latency.md) |
| Clocks, resets, regulators, power domains | Dependency-aware enable, disable, rate control, power transitions | Confirm power ICs and safe board operating points; [State](status/power-thermal.md) |
| Pin control and GPIO | Pin functions, levels, pulls, interrupts | Confirm header routing, voltage domains, shared-pin exclusions; [State](status/buses-rtc.md#pins) |
| DMA and device address translation | Transfers, mapped buffers, cache synchronization, completion, recovery | DMA0 copied full pages and a range with different source and destination offsets. Check each device’s address limits and fault recovery. [State](status/memory-dma.md#dma) |
| UART | Exposed serial channels, streams and loopback | Pin routing, baud rates, flow control, receive overrun; [State](status/buses-rtc.md#uart) |
| I2C | Transactions and recovery on exposed and internal buses | Clock dependencies, power devices, sensor control; [State](status/buses-rtc.md#i2c) |
| External CAN | [USB gs_usb, SLCAN and SPI3 MCP2515 with GPIO interrupt](can.md) | Host models only. Verify physical adapters and bus traffic. |
| SPI | Transfers and exposed controller modes | Chip selects, DMA, shared pin functions; [State](status/buses-rtc.md#spi) |
| PWM and ADC | Applicable waveform and sampling interfaces | Routed channels, clocking, signal verification; [State](status/buses-rtc.md#pwm-and-adc) |
| SD, eMMC, UFS, SPI storage | Block access and recovery where populated or exposed; eMMC and UFS media absent on both current boards | Follow the [card-specific write rules](goal.md#preserve-recovery-and-storage). Qualify SD and applicable SPI storage, boot conflicts, voltage, capacity and power-loss behavior. [State](status/storage.md) |
| USB controllers and PHYs | USB0 console and device transfers, host serial, HID, camera and other supported classes | A direct keyboard delivered key events. The bus-powered hub admitted the 90 mA keyboard and refused the 500 mA XIAO configuration. Through-hub input and unplug recovery remain open. [State](status/usb.md) |
| Type-C and display multiplexing | Role/orientation and applicable display alternate modes | Default USB power on hardware. Qualify the [6 W PD offer](typec.md#bounded-pd-and-displayport-profile), shared PHY and display modes. [State](status/usb.md#host-and-type-c) |
| Wi-Fi | Firmware transport, scan, association, supported connection modes, packet interface | AIC8800D80 on SDC1, tuned SDIO, coexistence, reconnect and address renewal. [State](status/radio.md) |
| Bluetooth controller and profiles | Bonds, BLE HID, hands-free audio gateway and voice packets | UART1 H4, shared radio power, profile interoperability, voice transport and codec support. [State](status/radio.md) |
| Audio controllers | I2S input/output and other routed audio functions; timestamped PCM | I2S0 reused the DMA channel from 16 kHz mono capture for 44.1 kHz stereo playback. Internal loopback verified the samples and FIFO drain with the pins disabled. Header playback, microphone input and I2S1 Bluetooth PCM need external checks. No microphone is attached. [State](status/audio.md) |
| CSI receivers and PHYs | Camera capture, modes, synchronization, errors, frame buffers | CAM1 delivers two-lane RAW10. CAM2 and DMA retirement after faults remain open. [State](status/camera-isp.md) |
| OV5640 and OV5647 | Sensor control, supported MIPI modes, exposure and frame delivery | CAM1 on 3-3 captures all four OV5647 sizes through 2592 × 1944. Live exposure and gain updates work at VGA. Automatic metering and physical OV5640 capture remain open. [State](status/camera-isp.md) |
| Image processing | Pixel conversion, ISP controls, scaling, exposure/white-balance integration | Sensor tuning, buffer formats, documented dimensions; [State](status/camera-isp.md) |
| Display engine | Scanout, composition, synchronization and supported formats | Buffer sharing, display clocks, bandwidth; [State](status/display-g2d.md#display-outputs) |
| HDMI | Output modes, detection, applicable audio | Host checks cover 48 kHz stereo over I2S3. Verify scanout and audio on an HDMI receiver. [State](status/display-g2d.md#display-outputs) |
| MIPI DSI | Host operation, panel commands, scanout, backlight integration | Schematic routes four DSI1 lanes to LCD; no display connected, panel undecided; timings, power sequence, touch separate; [State](status/display-g2d.md#display-outputs) |
| DisplayPort | DP output through documented V1.2 TYPEC24 lanes/AUX and Type-C alternate mode | Qualify actual revision, negotiation/orientation, HPD handling, COMB0 exclusion, link training and sink output; [State](status/display-g2d.md#display-outputs) |
| G2D | Native 2D fill/copy, scaling, blending, rotation and format conversion | Shared DE_SYS power/clocks, RCQ, IOMMU master 10, memory ownership and physical output correctness; [State](status/display-g2d.md#g2d) |
| GPU | Memory management, submissions, graphics/compute runtime, recovery | Firmware compatibility, compiler, queue synchronization and recovery under load. Two queues render exact frames alongside speech inference. [State](status/gpu.md) |
| NPU | Model loading, inference, compiler/runtime interface, recovery | Operator and shape coverage, buffer ownership and recovery. Alternating speech tiles match under graphics load. [Saved 1080p inputs](status/latency.md) reached checked inference at 30 fps with 1 kHz control. [State](status/npu.md) |
| Video and image codecs | Supported encode/decode operations through application APIs | The application API decoded successive JPEGs, 1080p Baseline and 720p High H.264, and four 2048 × 1080 HEVC Main pictures across three calls. All four also matched the reference after cropping to 2038 × 1070. Continuous H.264 and HEVC decode and wider profiles remain open. [State](status/video.md) |
| DI301 deinterlacer | Offline weave, motion-adaptive processing, TNR, film detection and supported formats | Shared DE_SYS power/clocks, guarded master-9 mappings, DMA visibility and physical field processing; [State](status/video.md) |
| PCIe | Link, configuration, interrupts, DMA and endpoint interface | COMB1, endpoint, DMA containment, link recovery and boot conflicts. [State](status/pcie.md) |
| RTC and watchdog | Time retention, alarms, independent reset/recovery | Backup power population, clock source, reset-cause reporting; [State](status/buses-rtc.md#rtc-and-watchdog) |
| Thermal and frequency control | Temperature, throttling, supported operating points | Calibration, power coordination, load measurements; [State](status/power-thermal.md) |
| Crypto, random, identity and secure storage | Applicable hardware operations and trusted firmware interfaces | Confirm silicon features, ownership, immutable provisioning state; [State](status/security.md) |
| Always-on processors and mailboxes | E902 management-core ownership, existing firmware/mailbox services and sleep/wake coordination | Resolve firmware/shared-resource ownership and cold-start remote-writer exclusion; no physical control or drain qualification; [State](status/power-thermal.md#management-processor) |
| Remaining SoC/board functions | Audit LEDs, buttons, infrared, Ethernet, debug and other blocks | Distinguish routed devices, internal functions, and unavailable pins; [State](status/buses-rtc.md#remaining-functions) |

The [one-minute mixed test](designs/concurrent-accel.md#sustained-progress)
covers CPU streaming, both compute queues and thermal observation together.
The [mixed cooling test](designs/concurrent-accel.md#passive-cooling-with-live-queues)
shows a CPU clock step and recovery while both queues stay open. Live
accelerator clock changes and fault recovery under load remain open.

Missing peripherals block their physical qualification. Shared-resource
constraints and mutually exclusive configurations belong with each subsystem.
All required rows need physical qualification before hardware support is complete.
The [hardware evidence worklog](hardware-worklog-20261031.md) retains dated
measurements and frozen-input details.

## Subsystem expansion

These interfaces support applications and optional peripherals.
The issues track implementation and evidence. An optional adapter or sensor
does not change the qualification requirements for onboard hardware.

### Shared acquisition and media services

- [Sample timing](https://github.com/pedapudi/sunstoneos/issues/21). Use the
  system counter for GPIO, camera and audio. Tell callers when each timestamp
  was taken and where samples were lost.
- [Waiting on multiple devices](https://github.com/pedapudi/sunstoneos/issues/22).
  A [caller-owned set](../include/sunstone_wait.h) combines USB, UART and GPIO
  events against one deadline. Verify CAN adapter wakeups on a physical bus.
- [Image buffers](https://github.com/pedapudi/sunstoneos/issues/23). G2D reads
  decoded JPEG output and can [share NV12 input with the encoder](status/video.md).
  Verify that a delayed reader prevents reuse after a fault.
- [Continuous PCM](https://github.com/pedapudi/sunstoneos/issues/24).
  Applications can [borrow capture and playback periods](../include/sunstone_audio_stream.h).
  Verify continuity and restart with an external source or sink.

### USB peripherals and robotics

- [USB Ethernet](https://github.com/pedapudi/sunstoneos/issues/25).
  An application can select CDC ECM in place of Wi-Fi. Check DHCP and a
  fresh SSH connection after physical reattachment.
- [USB audio](https://github.com/pedapudi/sunstoneos/issues/26).
  A [borrowed microphone period](../include/sunstone_usb_mic.h) remains valid
  through unplug in the host model. Readers receive complete samples before
  a missed interval, then `SS_USB_MIC_LOST`. Verify capture alongside hub traffic.
- [Concurrent CAN](https://github.com/pedapudi/sunstoneos/issues/36).
  The [USB driver](can.md) buffers a new channel’s first frame while the
  adapter acknowledges startup. The host model exercises two channels.
  Measure queue delay and bus timing with physical peers.
- [Pulse counting and timed outputs](https://github.com/pedapudi/sunstoneos/issues/27).
  Count GPIO interrupts without storing every event. Let a caller specify the
  output level to apply when a command expires.
- [Motion sensors](https://github.com/pedapudi/sunstoneos/issues/28). Read an
  accelerometer or inertial measurement unit over SPI or I²C. Associate samples
  with the data-ready interrupt and report units and gaps.

### Additional peripherals and deployment

- [External time](https://github.com/pedapudi/sunstoneos/issues/29). Relate a
  pulse-per-second input to local samples and report timing uncertainty.
- [Removable storage](https://github.com/pedapudi/sunstoneos/issues/30).
  The [USB reader](../sdk/usb-file/usb_file.h) finds one primary FAT32 partition
  or takes explicit bounds. Moving a file handle keeps reads bound to the
  original attachment. Verify media replacement during a physical read.
- [Application recovery](https://github.com/pedapudi/sunstoneos/issues/31).
  Validate typed settings, supervise application health and recover a working
  configuration and image after an interrupted update.
- [Worker supervision](https://github.com/pedapudi/sunstoneos/issues/35).
  A [worker watch](designs/app-abi.md) on 3-1 detected a stalled task.
  The [RTC record](status/latency.md) survived the reset to FEL.
  Check the [retained diagnosis](designs/card-boot.md#the-boot-timeline-records-each-handover)
  after a physical autonomous restart. The host model covers this path.
- [Touch and graphics](https://github.com/pedapudi/sunstoneos/issues/32).
  Combine display and input services in an optional drawing and touch library.
- [Suspend and wake](https://github.com/pedapudi/sunstoneos/issues/33).
  Identify which devices can block sleep or wake the board and who owns shared
  resources while the application cores sleep.
- [Industrial serial links](https://github.com/pedapudi/sunstoneos/issues/34).
  [RS-485](designs/serial-class.md) holds the UART through direction release.
  Measure turnaround with a transceiver and peer.
