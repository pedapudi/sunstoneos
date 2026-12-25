# Camera, display and USB device classes

**Status** — Implemented.

The sensor and display classes keep device protocols independent of board
wiring. The Camera Serial Interface (CSI) service implements the shared
camera mode and borrowed-frame contract (`include/sunstone_camera.h`), and
the USB Video Class (UVC) adapter implements that same contract in host
checks. Native USB webcam applications use the separate `ss_usb_camera_*`
API returning borrowed frame payload slices.
[Camera interface](../../include/sunstone_camera.h) ·
[USB application API](../../include/sunstone_app.h)

**Software evidence** covers sensor lifecycle, camera modes and buffer
ownership, Extended Display Identification Data (EDID) and DisplayID
parsing, panel sequences, and USB Human Interface Device (HID), serial,
UVC, and Type-C behavior.
[Device-class checks](../evidence/device-classes.jsonl)

**Board-demonstrated scope** includes a returning USB keyboard run with 17
ordered press and release events on port 3-1, USB webcam streaming in YUYV
and MJPEG, MJPEG streaming recovery after unplug and replug, and native
mini-HDMI controller register access. On port 3-3, [CAM1](camera-isp.md)
streams live OV5647 frames to the neural processing unit (NPU). Visible
HDMI output still needs physical evidence. [USB status](usb.md) ·
[OS device services](../os-device-services.md#display-outputs)

## Capabilities

| Capability | Status | Scope | Evidence and design |
| --- | --- | --- | --- |
| CSI camera | CAM1 verified with OV5647, OV5640 host-checked | OV5640 YUV422 to NV16 and OV5647 RAW10 to single-plane Bayer words using two or four capture slots | [CSI camera](../os-device-services.md#csi-camera), `checks/camera-service.py` |
| Image Signal Processor 0 (ISP0) live RAW processing | open | Demosaicing, color processing, and sensor feedback | [Camera and ISP status](camera-isp.md) |
| Display connector and panel classes | host-checked | EDID parser verified against 20,000 mutated inputs under sanitizers | `device-classes-host-checks` in [device-classes.jsonl](../evidence/device-classes.jsonl) |
| Native mini-HDMI | implemented and host-checked | EDID-filtered 720p60 and 1080p60 scanout from application buffers in `XRGB8888` or `RGB565` | [Display outputs](../os-device-services.md#display-outputs), `checks/display-service.py` |
| USB HID, serial, UVC and Type-C | implemented, host-checked, and board-demonstrated within cited scope | Keyboard input, YUYV and MJPEG webcam, Communications Device Class Abstract Control Model (CDC-ACM) serial, and FUSB302 source power | [USB status](usb.md), [USB records](../evidence/usb.jsonl) |
| Physical measurements across device classes | open | CSI timing and drain, visible HDMI pixels, representative USB load, and power | `device-classes-physical-measurements` (not run) |

## Open work

1. Capture a known scene with each supported CSI sensor, verifying pixel
   layout, frame timing, interrupt delivery, and buffer reuse across stop
   and restart. Connect live RAW input to ISP0 and qualify its output and
   drain. [OV5647](../camera.md#live-ov5647-exposure-and-gain) already
   accepts live exposure and gain updates, while automatic metering under
   changing light and OV5640 controls remain open.
2. Display a known test pattern on a 1080p60 HDMI sink, verify page flips
   and clean teardown, and admit additional modes against measured clock
   and sink behavior. MIPI Display Serial Interface (DSI) needs a selected
   panel (the LCD planner currently rejects the 1,280-line LG panel, and
   the phase-locked loop planner rejects the Innolux 56.9 MHz mode).
   Parallel LCD has no routed board connector. DisplayPort admits one EDID
   extension inside its 256-byte result.
3. Qualify USB keyboard reconnect, mouse input, and timing and CPU load
   under concurrent webcam traffic. The Type-C adapter targets the FUSB302
   on `S_TWI1`, so a different Type-C controller would need its own adapter.

## Evidence

Board results with a queue entry are recorded in
`docs/evidence/device-classes.jsonl` and added with `tools/evidence.py add`.
