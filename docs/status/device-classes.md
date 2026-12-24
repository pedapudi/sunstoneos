# Camera, display and USB device classes

**Status: implemented.**

The sensor and display classes keep device protocols separate from board wiring.
The CSI service exposes the shared camera mode and retained-frame interface.
The USB Video Class (UVC) adapter also implements that interface in host
checks. The native USB webcam applications use the separate
`ss_usb_camera_*` functions and return frame payload spans.
[Camera interface](../../include/sunstone_camera.h),
[USB application API](../../include/sunstone_app.h).

**Software evidence** covers sensor lifecycle, camera modes and buffer
ownership, EDID and DisplayID parsing, panel sequences, and USB HID, serial,
UVC and Type-C behavior. [Device-class checks](../evidence/device-classes.jsonl).

**Board-demonstrated scope** includes a returning USB keyboard run with
17 ordered press and release events on port 3-1, USB webcam streaming in
YUYV and MJPEG, and MJPEG streaming recovery after unplug and replug. Native
mini-HDMI controller register access has run on the board. [CAM1](camera-isp.md) feeds live
OV5647 frames to the NPU on 3-3. Visible HDMI output still needs
physical evidence. [USB status](usb.md),
[OS device services](../os-device-services.md#display-outputs).

## Capabilities

| Capability | Status | Scope | Evidence and design |
| --- | --- | --- | --- |
| CSI camera | CAM1 verified with OV5647, OV5640 host-checked | OV5640 YUV422 to NV16 and OV5647 RAW10 to single-plane Bayer words, using two or four capture slots | [CSI camera](../os-device-services.md#csi-camera), `checks/camera-service.py` |
| ISP0 live RAW processing | open | demosaic, color processing and sensor feedback | [Camera and ISP status](camera-isp.md) |
| Display connector and panel classes | host-checked | EDID parser checked with 20,000 mutated inputs under sanitizers | `device-classes-host-checks` in [device-classes.jsonl](../evidence/device-classes.jsonl) |
| Native mini-HDMI | implemented and host-checked | EDID-filtered 720p60 and 1080p60 scanout from application buffers, in XRGB8888 or RGB565 | [Display outputs](../os-device-services.md#display-outputs), `checks/display-service.py` |
| USB HID, serial, UVC and Type-C | implemented, host-checked and board-demonstrated within the cited scope | keyboard input, YUYV and MJPEG webcam, CDC-ACM and FUSB302 source power | [USB status](usb.md), [USB records](../evidence/usb.jsonl) |
| Physical measurements across device classes | open | CSI timing and drain, visible HDMI pixels, representative USB load and power | `device-classes-physical-measurements` (not run) |

## Open work

1. Capture a known scene with each supported CSI sensor. Verify pixel layout,
   frame timing, interrupt delivery and reuse of buffers after stop and
   restart. Then connect live RAW input to ISP0 and qualify its output and
   drain. The [OV5647](../camera.md#live-ov5647-exposure-and-gain) accepts
   exposure and gain updates during capture. Automatic adjustment under
   changing light and OV5640 controls remain open.
2. Show a known pattern on a 1080p60 HDMI sink, verify page flips and teardown,
   then admit additional modes against measured clock and sink behavior.
   DSI needs a selected panel. The LCD planner currently refuses the
   1280-line LG panel, and the PLL planner refuses the Innolux 56.9 MHz mode.
   Parallel LCD has no native board route. DisplayPort admits one EDID
   extension in its 256-byte result.
3. Qualify USB keyboard reconnect and mouse operation, plus timing and CPU cost
   under concurrent camera traffic. The Type-C adapter supports the FUSB302
   on S_TWI1. A different controller requires a corresponding adapter.

## Evidence

Board results with a queue entry are records in `docs/evidence/device-classes.jsonl`, added with `tools/evidence.py add`.

<!-- evidence-table:begin -->
2 records in `docs/evidence/device-classes.jsonl`; run `tools/evidence.py sync` to regenerate this table.

| Entry or record | Date | Port | Image | Outcome | Verdict | Measurements |
| --- | --- | --- | --- | --- | --- | --- |
| `device-classes-host-checks` | 2026-11-01 |  | `` | not-run | passed | mutated_edids_sanitized 20000 edids, edid_blocks_parser_max 8 blocks, edid_blocks_hdmi_transport 4 blocks, dp_result_bytes 256 bytes, innolux_refused_mode 56.9 MHz, lg_refused_lines 1280 lines |
| `device-classes-physical-measurements` | 2026-11-02 |  | `` | not-run | inconclusive |  |
<!-- evidence-table:end -->
