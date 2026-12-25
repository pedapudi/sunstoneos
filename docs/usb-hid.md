# USB keyboard and mouse input

Universal Serial Bus (USB) Human Interface Device (HID) keyboards and mice run under the single USB owner task on FreeRTOS. On board port `3-1`, a directly attached boot keyboard [delivered press and release events](status/usb.md) and a keyboard enumerated behind a USB2 hub. Input traffic through a hub, physical hotplug, mice, and electrical timing remain unverified on hardware. TinyUSB enumerates HID interfaces and drives interrupt IN transfers. The USB owner task parses each interface's HID report descriptor (`drivers/usb/host/hid.c`), decodes completed reports, and publishes transitions to the application kit.

## Application API and example

Applications read discrete keyboard and pointer events through `include/sunstone_app.h` using `ss_input_open`, `ss_input_event`, and `ss_input_dropped`. One application consumer owns the input queue. Call `ss_input_open(events)` once with a power-of-two capacity up to `2^31`, sized for the peak report rate multiplied by the longest interval between reads. The queue comes from the memory ledger and persists until the operating system (OS) stops. `ss_input_open` returns `1` on success (including a repeat call with the same depth) and `-1` on refusal. Events arriving before open are dropped.

`ss_input_event` copies the oldest queued `struct ss_input_event` and returns `1`. When no event is waiting, it returns `0` while any input device stays attached, `SS_USB_NO_DEVICE` if no input device has attached yet, `SS_USB_HOST_FAILED` if the USB host failed, or `-1` after the last input device disconnects or before `ss_input_open`. Track held keys and buttons by `event.attachment`. If an interface detaches, the queue discards its unread presses and motion while delivering queued release events under the old attachment number with cleared button and modifier masks. If the queue fills, incoming events (including releases) are dropped and counted by `ss_input_dropped`.

```c
#include "sunstone_app.h"

void read_input_loop(void)
{
    if (ss_input_open(64) != 1) ss_fail(1);
    for (;;) {
        struct ss_input_event ev;
        int r = ss_input_event(&ev);
        if (r == 1) {
            /* Handle SS_INPUT_KEY (ev.usage, ev.value, ev.modifiers)
             * or SS_INPUT_POINTER (ev.x, ev.y, ev.wheel, ev.buttons). */
        } else if (r == 0 || r == SS_USB_NO_DEVICE) {
            ss_usb_wait(10000);
        } else {
            break;
        }
    }
}
```

The legacy `ss_key_report` mailbox remains available for applications that consume raw eight-byte boot snapshots. It preserves the first unread snapshot while each keyboard interface retains its newest pending snapshot. As the reader consumes the mailbox, the USB owner publishes pending snapshots in sequence order. Detach invalidates unread snapshots for that attachment while letting a reader finish copying a snapshot it already claimed. Prefer `ss_input_event` for new code because it handles arbitrary report descriptors and mice alongside keyboards.

## Decoder interface inside the USB owner

The internal decoder interface in `include/sunstone_usb_hid.h` accepts caller-owned `struct sunstone_usb_hid` state and a synchronous `sunstone_hid_emit` callback running on the USB owner task. The callback receives `SUNSTONE_HID_ATTACH`, `SUNSTONE_HID_KEY`, `SUNSTONE_HID_BUTTON`, `SUNSTONE_HID_MOTION`, and `SUNSTONE_HID_DETACH` events. Keyboard usages follow USB HID Usage Page 7, with modifier keys mapped to usages 224 through 231 (`0xe0` through `0xe7`). The decoder emits state transitions once and leaves key repeat to the consumer. Attach and detach events carry `SUNSTONE_HID_KEYBOARD` and `SUNSTONE_HID_POINTER` capability flags. Callbacks must copy each event before returning, report queue overflow explicitly, and avoid reentering the decoder.

## Report protocol and state ownership

Boot keyboards and three-byte boot mice work through their standard HID report descriptors. TinyUSB must switch boot-capable interfaces to Report protocol before mounting by calling `tuh_hid_set_default_protocol(HID_PROTOCOL_REPORT)` prior to enumeration. Leaving TinyUSB in its default Boot protocol would cause a report-ID descriptor to disagree with the received wire layout. A failed protocol switch blocks decoder admission.

TinyUSB assigns each mounted HID interface a bus-wide `uint8_t` instance number and reserves `255` (`UINT8_MAX`) for lookup failure. The host therefore reserves one decoder record per shared non-control endpoint up to 255 records (`A733_XHCI_HID_INTERFACES` in `include/a733_xhci.h`), which evaluates to 255 in the default 127-device image. Other USB classes share the same non-control endpoint pool. Both the device descriptor parser and TinyUSB accept interface numbers 0 through 31.

Each mounted interface binds its USB bus address, TinyUSB instance, and nonzero attachment generation. The transport assigns a fresh generation whenever an address or interface is reused, and the decoder refuses reports or detach calls with a mismatched generation. This generation guard supplements transport Direct Memory Access (DMA) completion and session checks without replacing hardware quiescence proof.

When decoding a report, `sunstone_usb_hid_report` computes the full replacement state before emitting any event. Short or malformed reports publish nothing and leave held keys and buttons unchanged. Keyboard rollover reports (`0x01` ErrorRollOver) also preserve held state and return `2`. On a valid update, the decoder emits ordinary key releases first, modifier transitions next, and new ordinary key presses last so six-key rollover slots vacate cleanly. Reports with distinct report IDs maintain independent held bitmaps and publish their union, preventing one report ID from releasing a key still held by another. On unmount, the decoder emits releases for every held key and button before emitting `SUNSTONE_HID_DETACH`.

## Report descriptors size decoder storage

The descriptor parser supports short HID items, global Push and Pop stacks, nested collections, report IDs, explicit usage lists, and usage ranges. Keyboard input supports both selector arrays and variable bitmaps, including modifier fields and n-key rollover bitmaps. Mouse input supports variable buttons and signed relative X, Y, and wheel axes, including packed 12-bit fields. Fields belonging to other application collections are skipped while preserving byte and bit offsets and report IDs.

During `sunstone_usb_hid_mount`, the decoder allocates report records, input fields, explicit usage tables, and temporary parser stacks from cached kernel ledger memory (`apps/os/usb-service.c` and `drivers/usb/host/hid.c`), sizing its receive buffer from the longest declared input report plus the report-ID byte when numbered. TinyUSB requests the exact descriptor length declared by the interface and the transport requires that full byte count before passing the descriptor onward. Truncated replies stay refused with their control state retained so leftover bytes from an earlier enumeration cannot complete a descriptor. TinyUSB's enumeration buffer and the eXtensible Host Controller Interface (xHCI) 4 KiB bounce extent bound descriptor and report transfer sizes. An interface whose longest input report exceeds `input_limit` fails to mount.

Each decoded field holds at most 32 bits per element. The event API represents keyboard usages 0 through 255 and up to 32 mouse buttons. Consumer control pages, horizontal pan, absolute pointers, light-emitting diode (LED) states, and output reports have no event API. The parser rejects long items, usage delimiters, and mouse arrays. After mount completes, report decoding performs no dynamic allocation. On detach, the host revokes controller bounce destinations before freeing the interface's report buffer.

## Host evidence and remaining hardware checks

Host test suites compile the actual TinyUSB HID class, descriptor decoder, xHCI driver, and OS service under AddressSanitizer and UndefinedBehaviorSanitizer.

- `checks/usb-generic-host.py` tests a standard keyboard report and a 67-byte report governed by a descriptor exceeding 1 KiB with 9 report IDs, more than 48 fields, 33 explicit usages in one item, nested collections, and 5 consecutive global Push items.
- `checks/usb-hid-ledger.py` checks cached parser allocation, initialization failure paths, and preservation of the report buffer until device close across 1 and 127 enabled slots.
- The transport adapter regression covers every truncated HID report descriptor length alongside exact completion.
- `checks/usb-keyboard-client.py` tests two keyboards, unplug, address reuse, and concurrent mailbox reads under AddressSanitizer, UndefinedBehaviorSanitizer, and ThreadSanitizer.
- `checks/app-usb-service.c` tests `ss_input_event` detach handling with a second keyboard or mouse attached, interface reuse, and queue overflow.

Public Wireshark captures supply independent descriptor and report replay checks.

| Recording | Descriptor | Captured reports | Decoder result |
| --- | --- | --- | --- |
| Microsoft keyboard | Packet 20, 60 bytes | 211 | 18 key changes with attachment and detachment |
| Logitech receiver keyboard | Packet 22, 59 bytes | 106 idle reports | Attachment and detachment with no captured key press |
| Logitech receiver mouse | Packet 29, 148 bytes | 128 | 128 motion events with attachment and detachment |

The replay fixture extracts each descriptor by pairing USB control requests with completions and compares every emitted event against an independent fixed-layout decoder. The Logitech receiver mouse uses report ID 2 and packed 12-bit signed axes. Raw captures stay outside tracked source and are pinned by URL, SHA-256 digest, packet number, and license limits in [usb-hid-sources.json](usb-hid-sources.json).

Physical board checks remain open for mouse input, hub-attached keyboard traffic, held-key and held-button release during unplug, bus address reuse with a new generation, transfer errors, and combined keyboard-mouse receivers.
