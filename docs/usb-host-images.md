# USB host qualification images and attachment

This guide describes the current native Universal Serial Bus (USB) host operating system (OS) images in SunstoneOS, how to build and launch them on an Orange Pi Zero 3W board, and how to wire bench peripherals safely. See [USB status](status/usb.md) for current board evidence and open qualification items.

## Bench wiring checklist

- Keep TYPEC16 connected to the development host for board power, Allwinner FEL boot mode, and the USB0 console and result channel.
- Attach USB host peripherals to TYPEC24 (the USB-C and DisplayPort connector). If the peripheral loads exceed the [available bus power](usb2-host.md), use a separately powered high-speed USB2 hub with verified upstream backfeed protection so the hub supply covers the hub, webcam, and peripherals together.
- For Human Interface Device (HID) tests, connect a boot keyboard or mouse (directly or through a hub) and press keys during the observation window.
- For serial tests, connect a supported Communications Device Class Abstract Control Model (CDC ACM), CP210x, CH340/341, FT232/2232, or PL2303 device. For external Universal Asynchronous Receiver-Transmitter (UART) loopback or 1 Mbaud tests, match logic voltage levels and share ground. Never connect RS-232 voltages directly to TTL UART pins.
- For camera tests, connect a USB Video Class (UVC) webcam supporting 640 by 480 YUYV (4:2:2 packed YUV) or 1920 by 1080 Motion JPEG (MJPEG). Leave header pin 36 (PD2) undriven when running the `usb-webcam` real-time control mode.
- Keep TYPEC24 empty when running the standalone VBUS switch probe ([apps/usb-vbus/README.md](../apps/usb-vbus/README.md)) or `usb-empty-fail`.

TYPEC24 attachment is sensed by the FUSB302 Type-C controller on Secure Two-Wire Interface 1 (S_TWI1), and General-Purpose Input/Output (GPIO) pin PL8 controls the SY6280 switch from the board's 5 V supply to connector bus power (VBUS). Connector routing and power rules are documented in [USB host support](usb2-host.md) and [Type-C power](typec.md).

## Current native USB OS images

Every OS USB image links the shared OS services (`cmake/a733-os.cmake`), starts the USB host stack lazily on the application's first class call, allocates its 22 MiB non-cacheable Direct Memory Access (DMA) arena below 4 GiB from the unified memory ledger (`include/a733_usb_memory.h`, 12 MiB shared data pool plus 3 MiB retained Joint Photographic Experts Group (JPEG) area), and uses the registered OS stop sequence to halt eXtensible Host Controller Interface (xHCI) DMA and cut TYPEC24 VBUS on return.

| `SUNSTONE_APPLICATION` | CMake target | Source | Purpose and accessory on TYPEC24 |
| --- | --- | --- | --- |
| `usb-keyboard-check` | `sunstone-a733-os-usb-keyboard-check` | `apps/usb-keyboard-check/main.c` | Reads `ss_input_event` press and release events from a USB keyboard and reports event count and drops |
| `usbserial-probe` | `sunstone-a733-os-usbserial-probe` | `apps/usbserial-probe/main.c` | Exercises CDC ACM enumeration, modem lines, watchdog reset recovery, and 32 timed ESP32-S3 read-only memory (ROM) SYNC exchanges |
| `usb-webcam` | `sunstone-a733-os-usb-webcam` | `apps/usb-webcam/{main.c,control.c,camera.c}` | Captures UVC YUYV or 1080p30 MJPEG frames, optionally paired with a 1 kHz General-Purpose Analog-to-Digital Converter (GPADC) and GPIO control loop on CPU4 and Video Engine 0 (VE0) hardware JPEG decoding (`apps/usb-webcam/control.py`) |
| `usb-webcam-hotplug` | `sunstone-a733-os-usb-webcam-hotplug` | `apps/usb-webcam-hotplug/main.c` | Streams 1080p30 MJPEG across a manual unplug and replug, verifying sequence restart and zero slice mismatches or refused releases |
| `usb-empty-fail` | `sunstone-a733-os-usb-empty-fail` | `apps/usb-empty-fail/main.c` | Measures idle Type-C, power, and USB host wake counts on an empty TYPEC24 port and verifies clean stop on injected failure |
| `usb0-hold` | `sunstone-a733-os-usb0-hold` | `apps/usb0-hold/main.c` | Holds the OS resident so the host can issue USB0 console commands over TYPEC16 |

The standalone TYPEC24 VBUS probe (`a733-usb-vbus-probe`) lives separately in [apps/usb-vbus/README.md](../apps/usb-vbus/README.md) and qualifies PL8/SY6280 VBUS rise and fall times on an empty port (`1793570915607590841-5a219698`, `1793571535501560347-d0b1985c`, and `1793571557988499335-8426c3ed`).

## Building and launching an OS USB image

Configure each OS image under `~/.cache/sunstoneos/build/` using `tools/configure.py` and build its target with `cmake --build`. Substitute `APP` with one of the `SUNSTONE_APPLICATION` names above (for example, `usb-webcam`, `usb-keyboard-check`, or `usbserial-probe`).

```sh
py="$HOME/.cache/sunstoneos/venv/bin/python3"
build="$HOME/.cache/sunstoneos/build/os-$APP"

"$py" tools/configure.py "$PWD" "$build" \
  -DSUNSTONE_A733_OS=ON \
  -DSUNSTONE_APPLICATION="$APP" \
  -DCMAKE_C_COMPILER=/usr/bin/clang-21 \
  -DCMAKE_ASM_COMPILER=/usr/bin/clang-21 \
  -DCMAKE_CXX_COMPILER=/usr/bin/clang++-21 \
  -DPython3_EXECUTABLE="$py"

cmake --build "$build" --target "sunstone-a733-os-$APP" -j2
```

Images with a smaller DMA memory budget can pass `-DSUNSTONE_USB_HOST_DEVICES=N` (default 127) or narrow hub depth with `-DSUNSTONE_USB_HOST_HUB_TIERS=N` (default 5).

Launch any built OS image on the bench through the board runner ([launching an OS image](board-runner.md#launch-an-os-image-on-the-bench)), which manages fresh-FEL preparation, host-armed WDT0 watchdog supervision, bounded recovery, and frozen submission records. For `usb-webcam` control-window or MJPEG-decode runs, pass `--input control=PATH` and `--decoder apps/usb-webcam/control.py` as described in [measuring control during USB camera capture](status/usb.md#measuring-control-during-usb-camera-capture).

## Host verification and physical recovery rules

Before launching a modified USB image on hardware, run the host sanitizer suites that cover the affected layer.

- `checks/a733-usb2-host.py` for platform startup, xHCI core, interrupt moderation, and detach handling.
- `checks/a733-xhci-dma.py --devices 127` and `checks/usb-ledger-memory.py` for ledger-backed DMA layout and ownership.
- `checks/usb-host-classes.py` for hubs, power budgets, mass storage, CDC ECM, and CAN.
- `checks/usb-generic-host.py`, `checks/usb-serial.py`, `checks/usb-keyboard-client.py`, and `checks/uvc-frames.py` for HID, serial, UAC1, and UVC class contracts.

Host tests pin public device descriptors and traffic captures outside tracked source in [usb-hid-sources.json](usb-hid-sources.json), [usb-serial-sources.json](usb-serial-sources.json), [usb-serial-traffic-sources.json](usb-serial-traffic-sources.json), and [usb-uvc-sources.json](usb-uvc-sources.json).

Physical runs preserve microSD cards unless explicitly released as scratch media. After a fault that leaves USB state retained, the coordinator supervises recovery. Remove all board power and disconnect every external hub and accessory supply. Then restore FEL access on TYPEC16 and verify the same board’s identity.

[Historical image hashes](https://github.com/pedapudi/sunstoneos/blob/7bd3ae1502b776485888e421ce587101cc46583e/docs/usb-host-images.md#L64-L162)
