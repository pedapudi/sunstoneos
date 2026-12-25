# USB video host class

The central processing unit (CPU) runs the Universal Serial Bus (USB) Video Class (UVC) host protocol on FreeRTOS inside the USB owner task (`drivers/usb/host/uvc.c` and `drivers/usb/host/uvc-camera.c`). The driver supports Motion JPEG (MJPEG) and 4:2:2 packed YUV (YUYV) frame descriptors, version-dependent probe and commit controls, and USB 2.0 isochronous or bulk video streaming endpoints. See [USB status](status/usb.md) for current board webcam results, including 640 by 480 YUYV capture, 1920 by 1080 MJPEG capture at 30 frames per second, and hotplug recovery.

## Application API and example

Applications open a retained frame depth, optionally choose a mode, acquire completed frames, and release each frame's lease token explicitly through `include/sunstone_app.h` and `include/sunstone_usb_camera.h`.

- `ss_usb_camera_open(frames)` declares how many completed frames the operating system (OS) may publish while the application holds earlier frames. The driver adds one extra slot for the frame currently assembling. Calling `ss_usb_camera_acquire` without a prior open reserves one retained frame.
- `ss_usb_camera_modes(modes, max)` lists MJPEG (`SS_USB_FRAME_MJPEG`) and YUYV (`SS_USB_FRAME_YUYV`) modes across all configured cameras, ordered by descending frame area and then descending peak frame rate, and returns the total mode count even when `max` is smaller.
- `ss_usb_camera_select(&want, &chosen)` selects the largest matching mode across cameras. Passing zero for `format`, `width`, `height`, or `fps_max` matches any value. A selection made before a camera attaches is saved and applied on attach. Without a selection, the stream starts in the largest available mode.
- `ss_usb_camera_acquire(&frame)` returns `1` with a borrowed `struct ss_usb_camera_frame` containing read-only `slices`, `slice_count`, total `bytes`, dimensions, `format`, negotiated `max_bytes` (`dwMaxVideoFrameSize`), `completed_us` (system-counter microseconds at USB assembly completion), and `no_slot_drops` (frame starts dropped for lack of a free assembly slot). It returns `0` while waiting, `SS_USB_NO_DEVICE` if no camera is attached, `SS_USB_HOST_FAILED` if the USB host failed, or `-1` when no listed mode matches, the DMA page pool cannot hold the negotiated mode, or the stream failed. Selecting another mode on the same camera clears a mode or queue refusal immediately, whereas a stream failure or control stall requires reattachment.
- `ss_usb_camera_release(frame.token)` returns the frame's non-cacheable Direct Memory Access (DMA) page leases to the shared USB pool. To feed a contiguous buffer to a decoder, call `ss_usb_camera_copy(&frame, dst, cap)` and release `frame.token` regardless of whether the copy succeeded.

```c
#include "sunstone_app.h"
#include "sunstone_usb_camera.h"

void capture_one_mjpeg_frame(void *dst, size_t dst_cap)
{
    if (ss_usb_camera_open(1) != 1) ss_fail(1);
    const struct ss_usb_camera_mode want = {
        .format = SS_USB_FRAME_MJPEG, .width = 1920, .height = 1080, .fps_max = 30
    };
    struct ss_usb_camera_mode chosen;
    ss_usb_camera_select(&want, &chosen);

    struct ss_usb_camera_frame frame;
    int r;
    while ((r = ss_usb_camera_acquire(&frame)) == 0 || r == SS_USB_NO_DEVICE)
        ss_usb_wait(5000);
    if (r != 1) ss_fail(2);
    int copied = ss_usb_camera_copy(&frame, dst, dst_cap);
    ss_usb_camera_release(frame.token);
    if (!copied) ss_fail(3);
}
```

## Camera catalog, mode selection, and negotiation

The USB owner keeps one `struct sunstone_uvc_catalog` (`include/sunstone_usb_uvc.h`) per configured camera. The 4,096-byte host enumeration buffer (`SUNSTONE_UVC_CONFIG_BYTES`) bounds how many frame descriptors (`SUNSTONE_UVC_MODES`), alternate settings (`SUNSTONE_UVC_ALTS`), and discrete frame intervals (`SUNSTONE_UVC_INTERVALS = 57` per 255-byte frame descriptor) can be parsed. All supported modes within that buffer participate in selection.

One video stream runs at a time. Across attached cameras, selection prefers the largest pixel area, then the highest `fps_max` in whole frames per second, then attachment order, and finally descriptor order. Attaching a second camera leaves a running stream undisturbed. When the active camera disconnects, the host applies the current selection to remaining cameras once all borrowed frames return. Multi-camera failover has host model coverage only.

The owner drives asynchronous UVC control negotiation with `sunstone_uvc_negotiate_begin` and `sunstone_uvc_negotiate_complete`. Each return value of `1` supplies the next setup packet, data buffer, and length for `SET_CUR PROBE`, `GET_CUR PROBE`, and `SET_CUR COMMIT`. Isochronous endpoints and nonzero alternate settings then issue `SET_INTERFACE`. A bulk streaming endpoint on alternate setting 0 is already active after `SET_CONFIGURATION` because USB 2.0 section 9.4.10 permits a default-only interface to STALL `SET_INTERFACE`. Probe structures are 26 bytes before UVC 1.1, 34 bytes for UVC 1.1, and 48 bytes for UVC 1.5. The camera must accept the chosen format and frame index and may round the requested frame interval. Isochronous selection chooses the smallest alternate setting whose service-interval capacity holds the camera's negotiated `dwMaxPayloadTransferSize`.

## Zero-copy frame assembly and fault resynchronization

After negotiation finishes, the owner calls `sunstone_uvc_expect_mode` with the chosen mode. YUYV frame publication requires an exact byte count of `width * height * 2` and discards shorter frames.

Each completed UVC payload enters `sunstone_uvc_payload` together with its transport DMA lease. Each `struct sunstone_uvc_frame` stores up to `SUNSTONE_UVC_SLICES` (1,536) slice pointers pointing directly into the controller's non-cacheable pages with zero image copy. Zero-length isochronous packets, which make up roughly 80% of 1080p30 MJPEG microframes, are skipped cleanly (matching Linux `uvc_video_decode_isoc`). The transport keeps every referenced page untouched until the `ops.release` callback runs. Applications release frames through immutable generation and sequence tickets (`sunstone_uvc_release_ticket`). On disconnect, the class drops queued unassembled frames while preserving every acquired frame's DMA leases until explicit release. All UVC class functions execute solely on the USB owner task, and callers must release all acquired frames before reinitializing the class object.

Frame boundaries follow the UVC payload header Frame Identifier (FID) bit and End of Frame (EOF) flag. A toggling FID bit completes a nonempty preceding frame when no error occurred, and EOF completes the current frame immediately. Payload error bits, malformed headers, lost packets, or slice overflow discard bytes until the next FID transition. If a failed transfer yields no trustworthy header, the assembler also discards the first following frame before resynchronizing. The transport records a cumulative loss count on every packet completion so when a single interrupt delivers packets spanning multiple frames, the first packet after a loss still signals the gap without corrupting earlier valid frames.

Each frame can reference at most 1,536 USB page leases and at most the negotiated `dwMaxVideoFrameSize` bytes. At startup, the transport checks (`camera_depth_fits` in `drivers/usb/a733_xhci_tinyusb.c`) that the shared 3,072-page DMA pool can hold the requested retained frames, the assembling frame, and the transfer ring even when every packet fills its negotiated payload. A depth that cannot fit is refused before streaming begins.

For bulk video endpoints, `sunstone_uvc_payload_fragment` retains each transfer fragment separately, parsing the UVC header at payload start and applying EOF only at payload end. The transport identifies bulk payload boundaries from a short USB packet or from reaching `sunstone_uvc_negotiation.payload`. Physical bulk UVC streaming remains untested on hardware.

## Host tests and provenance

Host tests (`checks/usb-generic-host.py` and `checks/uvc-frames.py`) verify probe sizes across UVC versions, alternate-setting bandwidth choice, retained frame bytes, disconnect ownership, slice overflow, malformed headers, and queue backpressure. The descriptor fixture embeds all 38 YUYV and MJPEG modes and 11 isochronous alternate settings (up to 3,060 bytes per microframe) from a public Logitech C270 descriptor report, omitting audio and extension controls.

The control replay exercises nine real `GET_CUR PROBE` responses extracted from the Logitech MJPEG-switch capture attached to Wireshark issue 8414, confirming accepted frame sizes and selection of the 3,060-byte alternate setting. Because that capture carries no completed isochronous image payloads, host image assembly and fault tests use synthetic payloads. Raw reports and captures stay outside tracked source and are pinned by URL, revision, SHA-256 digest, and license terms in [usb-uvc-sources.json](usb-uvc-sources.json).

## Source

The UVC protocol implementation uses Linux v6.12 `drivers/media/usb/uvc/uvc_video.c` as its development reference for streaming probe sizes, probe and commit handshakes, payload header flags, zero-length packet skipping, and alternate-setting capacity selection. That upstream file is licensed under GNU General Public License (GPL) 2.0 only and remains source-available. Because Linux USB, Video4Linux2 (V4L2), memory allocation, and USB Request Block (URB) interfaces cannot execute on FreeRTOS, this driver implements owner-task callbacks and retained page leases directly on FreeRTOS while preserving the upstream copyright notice.

The downloaded reference file has SHA-256 `d5c1f227b0423736a4acfeb9da8ff57ff5f44c9fd8df33af56280cb76a20b2a9` and originates from <https://raw.githubusercontent.com/torvalds/linux/v6.12/drivers/media/usb/uvc/uvc_video.c>. The raw source remains outside the tracked tree.
