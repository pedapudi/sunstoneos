# USB device, host and Type-C

**Status: implemented.**

Native USB0 device transport and bounded xHCI and TinyUSB host classes have host and instruction-model evidence. Device results do not qualify source power or host peripherals.

The registered OS return path closes class admission, drains and halts xHCI,
retires its interrupt and transport loans, restores the local host platform and
waits for Type-C source stop. DONE requires all these proofs. Uncertain hardware
or an active borrowed JPEG operation retains FAULT and prevents terminal release
([owner audit](../designs/failure-return-audit.md)). This path is host-tested;
physical failure-return qualification remains open.

**Board-qualified scope:** High-speed inherited-clock USB0 PIO status, echo,
logging and return pass: native takeover clears SoftConn, completes a 40-byte
exchange, quiesces USB and returns responsively
(record `usb-session-takeover-r9-v3`); that takeover mode was deleted on
2026-12-14, and the USB0 start now resets the block from whatever state it
finds ([USB platform](../usb-platform.md)). On port 3-1, with TYPEC24 physically
empty, the source-disabled control, a one-second VBUS pulse and a ten-second
VBUS hold return normally; VBUS rises within 6.8 ms and falls within 2.0 ms
(records in the table below). Port 3-3 has passing full-speed ESP32-S3
enumeration, CDC-ACM control and data transfer, and disconnect and
re-enumeration after a peripheral watchdog reset. Paired returning runs
measure application-observed completion latency for 32 writes and 256
receive buffers on the same full-speed endpoint pair.

The empty-port inventory on 3-1 found zero devices and left xHCI stopped
(entry `1796938843694057933-114428e9`). That inventory lacks MaxSlots
and MaxPorts because the controller was inactive.

## Capabilities

| Capability | Status | Key figure | Evidence or design |
| --- | --- | --- | --- |
| USB0 takeover from the ROM device session (port 3-3), deleted 2026-12-14 | qualified on the board before deletion | exchange of 40 bytes sent, 1 packet received | [design](../designs/usb-session-takeover.md), `usb-session-takeover-r9-v3` |
| Type-C source-disabled control, one-second VBUS pulse, ten-second VBUS hold (port 3-1, TYPEC24 empty) | qualified on the board | VBUS rise at most 6.8 ms, fall at most 2.0 ms | [usb.jsonl](../evidence/usb.jsonl) |
| Host classes: HID, BOT sector reads, serial bridges, UVC | host-tested | 640 by 480 YUYV at 30 frames/s needs 18.432 MB/s | [design](../designs/usb-host-classes.md) |
| Full-speed CDC-ACM with attached ESP32-S3 (port 3-3) | qualified on the board for a returning lifetime | 8 SYNC replies before and after peripheral reset | `1796806484924109101-9476a4b9` |
| Serial completion timing with 40 µs xHCI moderation (port 3-3) | measured on the attached ESP32-S3 | receive gap 473 µs p50 and 1943 µs p95. Write completion 564 µs p50 and 2037 µs p95 | [Serial timing method](../usb-serial.md#serial-completion-timing), [USB evidence](../evidence/usb.jsonl) |
| Registered host and Type-C retirement | empty port and attached ESP32-S3 qualified on their respective boards | one shared three-second return deadline | [owner audit](../designs/failure-return-audit.md), [usb.jsonl](../evidence/usb.jsonl) |
| UVC webcam enumeration and isochronous streaming (port 3-1, camera attached) | measured on the board for a returning lifetime | USB Video Class camera, 640 by 480 YUYV, 614,400-byte frames in 230 isochronous slices | `1797229900677073780-4aa1580e`, `1797230093063200088-b97a5522`, `1797263931740738906-f156f33a` |
| UVC mode list and selection (port 3-1) | measured on the board for a returning lifetime | the camera lists 34 modes, MJPEG up to 1920 by 1080 at 30 frames/s and YUYV 1920 by 1080 at 5; the default selection streams MJPEG 1920 by 1080 (frames of 89,100 and 152,343 bytes) | `1797266169341284703-50787437`, `1797268058395008246-8dc6df9e` |
| UVC continuous MJPEG 1920 by 1080 stream (port 3-1) | measured on the board for a returning lifetime | every frame at 30 frames/s assembled (sequences 1, 32, 63 and 94 copied, 133 to 159 KB, all decode); no Ring Overrun; 1 ms interrupt moderation while the ring is open | `1797271210922995182-7f1d1852`, `1797271593800000911-953551d7` |
| UVC webcam unplug and replug while streaming (port 3-1) | measured on the board for a returning lifetime, six runs of one cycle each (cable out 1 to 20 s) all resumed; the run cited here is the first | MJPEG 1920 by 1080 at 30 frames/s: 1,080 frames, then `ss_usb_camera_acquire` answered -1 (disconnected) for 5.8 s, which includes the time the camera was out; the camera was identified again and 60 frames followed, sequence numbers restarting at 1; no slice-size mismatch and no refused release (`apps/usb-webcam-hotplug`) | `1797789738527875870-cdafeb12` |
| USB keyboard key events (port 3-1, keyboard attached) | measured on the board for a returning lifetime | attached 0.58 s after the first input call; 17 press and release events in typing order, none dropped (`apps/usb-keyboard-check`) | `1797791610197313000-702ae108` |
| Mouse, keyboard unplug and replug, additional serial devices and higher modes | open | none | open work 1 to 6 |

## Open work

1. Qualify HID, UVC and additional serial devices with their admitted
   topology, interrupt timing and the registered return path. The
   board's USB supply, pin and Type-C source facts are constants with
   their sources in `include/a733_board.h`. The application's first class
   call starts the USB host; nothing selects a device. The hardware supplies the FUSB302 Device ID and DWC_usb31
   release at startup. Gen1 requires admitted source current, COMB0 and
   topology authority.
2. Qualify physical devices, DMA visibility, interrupt delivery, source current and cutoff, sustained traffic, capture contents and continuity, serial flow control and overruns, repeated attachment and recovery. An overloaded output may stay above the controller threshold, so VBUS loss does not always reveal an overload.
3. Qualify physical cold start, fabric and security ownership, and wider USB1, USB2 and DWC3 operation.
4. Close the real-time gaps in the [real-time audit](driver-realtime-audit.md): a bounded privileged serial submission interface, more than one outstanding TX per endpoint, a connected IRQ wake path for the JPEG variant, and physical timing and idle current.
5. Shared application-kit lifecycle binding and verified stream stop. Mode selection is done
   (`ss_usb_camera_modes`, `ss_usb_camera_select`, [design](../designs/usb-host-classes.md#choosing-the-camera-mode)).
   The early stream stop is fixed (design: the ring arithmetic after the isochronous queue paragraph). The owner
   returned TDs at half the controller's rate (`1797270054522822201-04e45722`), and UVC dropped the frame around each
   empty interval. Open: at 1920 by 1080 MJPEG the USB2 owner still costs about 80 us per pass on core 0, which it
   shares with the PMIC, Type-C and power owners. At 40 us moderation that starved the PMIC owner past its 1 s
   window (`1797271401636214428-f4ceccce`). The core's load during a stream is not yet measured.
## Host and Type-C

**Board-qualified scope:** On port 3-1 with TYPEC24 empty, the Type-C, GPIO power and USB host owners
wake on events and the run returns through the registered USB path
(entry `1796755470812831084-aaa770a3`). On port 3-3, the attached serial
device exercises xHCI startup and the class, controller and Type-C return
path (entry `1796806484924109101-9476a4b9`).

TYPEC24, the USB-C and DisplayPort connector, requires a USB-C adapter or hub. The native stack supplies Type-C ownership, USB2 and selected Gen1 profiles, bounded hubs, HID, BOT sector reads and recovery, serial bridges, UVC and UAC1 microphone capture. Hot-plug inside an admitted adapter or hub connection is implemented; removing TYPEC24 requires a new attachment. The runner accepts finite `usb-class` probes through the watchdog marker, quiescence hook and normal-return receipt. The OS has registered host drain and Type-C stop on the returning stop path; their physical qualification still depends on the admitted topology and source-power facts. Image hashes and superseded queue entries are in [the image guide](../usb-host-images.md). See [host USB](../usb2-host.md) and [Type-C](../typec.md).

## Evidence

Designs: [USB0 takeover](../designs/usb-session-takeover.md) (deleted mode) (`docs/evidence/usb-session-takeover.jsonl`) and [host classes](../designs/usb-host-classes.md).

Board results are records in `docs/evidence/usb.jsonl`; add one with `tools/evidence.py add`.

<!-- evidence-table:begin -->
56 records in `docs/evidence/usb.jsonl`; run `tools/evidence.py sync` to regenerate this table.

| Entry or record | Date | Port | Image | Outcome | Verdict | Measurements |
| --- | --- | --- | --- | --- | --- | --- |
| `1793567391558674480-ec1dbf2c` | 2026-11-01 | 3-1 | `f4f58d544a58` | refused-before-launch | inconclusive | run_total 8.214 s |
| `1793570915607590841-5a219698` | 2026-11-01 | 3-1 | `28ee313dea47` | returned | passed | run_total 10.6 s |
| `1793571535501560347-d0b1985c` | 2026-11-01 | 3-1 | `9a241f3c7a3e` | returned | passed | run_total 11.467 s, vbus_rise_max 6.8 ms, vbus_fall_max 2 ms |
| `1793571557988499335-8426c3ed` | 2026-11-01 | 3-1 | `68a7b3702bfb` | returned | passed | run_total 20.616 s, vbus_rise_max 6.8 ms, vbus_fall_max 2 ms |
| `1796753009175084696-d01ff2ce` | 2026-12-08 | 3-1 | `203b08d208b0` | watchdog-reset | failed | run_total 20.832 s, board_time_at_stop 13.0426 s |
| `1796754875879109206-38965e28` | 2026-12-08 | 3-1 | `e00de774a515` | watchdog-reset | failed | run_total 19.758 s |
| `1796755019644667074-026c12ea` | 2026-12-08 | 3-1 | `598c901cfaa7` | watchdog-reset | failed | run_total 19.518 s |
| `1796755150711426928-1c50b190` | 2026-12-08 | 3-1 | `c55c747d9a21` | watchdog-reset | failed | run_total 19.632 s |
| `1796755368690674221-b472733f` | 2026-12-08 | 3-1 | `e27cb62d664e` | failure-return | inconclusive | run_total 23.073 s, typec_wakes 90, power_wakes 0, host_wakes 0 |
| `1796755470812831084-aaa770a3` | 2026-12-08 | 3-1 | `31968e447a04` | failure-return | passed | run_total 23.021 s, typec_wakes 1, power_wakes 0, host_wakes 0, return_rom_after_power_on 13.0634 s |
| `1796799498546775649-6eb4f39c` | 2026-12-08 | 3-1 | `36a73e050ce3` | failure-return | passed | run_total 23.647 s, typec_wakes 1, power_wakes 0, host_wakes 0 |
| `1796799500515299089-6fc4aca4` | 2026-12-08 | 3-3 | `36a73e050ce3` | failure-return | inconclusive | run_total 18.924 s, typec_wakes 255, power_wakes 24, host_wakes 0, dcdc3_at_return 1050 mV |
| `1796800993333150057-efa66e80` | 2026-12-09 | 3-3 | `a43cc9e5db73` | failure-return | passed | run_total 19.026 s, cc_class 0 x5 |
| `1796801777994423255-69b460d9` | 2026-12-09 | 3-3 | `69377692e721` | watchdog-reset | passed | run_total 17.56 s, fault_record 0 xa2988e2a |
| `1796802196116683483-f6180002` | 2026-12-09 | 3-3 | `a9fe680f27f1` | watchdog-reset | failed | run_total 16.395 s, serdes_13c0 0 x0 |
| `1796802871446315087-dfcf2c0a` | 2026-12-09 | 3-3 | `28c042a9fb85` | watchdog-reset | failed | run_total 31.638 s, stop_reason 5 code |
| `1796803878482733172-7472131e` | 2026-12-09 | 3-3 | `2ca54af24131` | returned | passed | run_total 36.239 s, vid 12346 x0, pid 4097 x0, speed 1 xhci-psi, interfaces 3 count |
| `1796804001753804215-36087b44` | 2026-12-09 | 3-3 | `fcd3b041efac` | returned | passed | run_total 36.997 s, vid 12346 x0, pid 4097 x0 |
| `1796804003696319865-35077b75` | 2026-12-09 | 3-3 | `fcd3b041efac` | returned | passed | run_total 36.727 s, vid 12346 x0, pid 4097 x0 |
| `1796804604894379458-f5891ea3` | 2026-12-09 | 3-3 | `ec7760e123a0` | watchdog-reset | failed | run_total 17.468 s |
| `1796804728830958956-265955d8` | 2026-12-09 | 3-3 | `3ce1ff51708e` | watchdog-reset | passed | run_total 17.928 s |
| `1796804818953652501-f8b3176c` | 2026-12-09 | 3-3 | `7499b665d617` | watchdog-reset | passed | run_total 17.389 s |
| `1796805006283525360-39757487` | 2026-12-09 | 3-3 | `559624ff5d4a` | watchdog-reset | failed | run_total 27.26 s |
| `1796805070954657081-1e17a652` | 2026-12-09 | 3-3 | `a15eca15d738` | failure-return | passed | run_total 21.805 s |
| `1796805162197867005-5d3068f0` | 2026-12-09 | 3-3 | `1453d95d9be9` | returned | passed | run_total 22.164 s |
| `1796805323669927115-54709717` | 2026-12-09 | 3-3 | `c601cb930be2` | watchdog-reset | failed | run_total 18.03 s |
| `1796805434855087347-d1c92c80` | 2026-12-09 | 3-3 | `4545687ac804` | watchdog-reset | failed | run_total 16.868 s |
| `1796805589943755980-4bde1236` | 2026-12-09 | 3-3 | `83dea891febd` | watchdog-reset | failed | run_total 17.963 s |
| `1796805689169398578-29db6283` | 2026-12-09 | 3-3 | `8809126b0033` | watchdog-reset | failed | run_total 19.68 s |
| `1796805794526489918-e7737e15` | 2026-12-09 | 3-3 | `01a57ccedaef` | watchdog-reset | passed | run_total 18.695 s |
| `1796806003991980965-ac979bdd` | 2026-12-09 | 3-3 | `03c2849def44` | watchdog-reset | failed | run_total 18.236 s |
| `1796806118006142822-8333e467` | 2026-12-09 | 3-3 | `eb3e538550c6` | failure-return | failed | run_total 22.663 s |
| `1796806319758883979-5cd2eb7e` | 2026-12-09 | 3-3 | `79a723fc84b8` | failure-return | passed | run_total 29.799 s |
| `1796806484924109101-9476a4b9` | 2026-12-09 | 3-3 | `78381ab8e0b0` | returned | passed | run_total 23.774 s |
| `1796938843694057933-114428e9` | 2026-12-10 | 3-1 | `32f9c48dcb2b` | returned | passed | run_total 30.775 s, devices 0, controller_capabilities_read 0, launch 15.8724 s |
| `1796969311680322318-d299754f` | 2026-12-11 | 3-3 | `9b9afaa102f4` | returned | passed | run_total 28.344 s, sync_commands 32 count, sync_replies 256 count, receive_completions 256 count, write_p50 550.75 µs, write_p95 2025.21 µs, write_max 2026.29 µs, first_rx_p50 718.292 µs, first_rx_p95 2193.12 µs, first_rx_max 2195.38 µs, last_rx_p50 5825.83 µs, last_rx_p95 7350.12 µs, last_rx_max 7385.96 µs, rx_gap_p50 565.417 µs, rx_gap_p95 1962.62 µs, rx_gap_max 2080.62 µs |
| `1796969423102935228-ba12d102` | 2026-12-11 | 3-3 | `4d635e967b34` | returned | passed | run_total 26.69 s, sync_commands 32 count, sync_replies 256 count, receive_completions 256 count, write_p50 564.083 µs, write_p95 2036.79 µs, write_max 2041.17 µs, first_rx_p50 732.583 µs, first_rx_p95 2210.46 µs, first_rx_max 2211 µs, last_rx_p50 5483.08 µs, last_rx_p95 6970.71 µs, last_rx_max 7012.83 µs, rx_gap_p50 472.917 µs, rx_gap_p95 1943.12 µs, rx_gap_max 1989.08 µs |
| `1797229602589969381-83685ca1` | 2026-12-14 | 3-1 | `9f0e52a79d9e` | watchdog-reset | failed | run_total 54.558 s |
| `1797229900677073780-4aa1580e` | 2026-12-14 | 3-1 | `8859f48bcd9e` | returned | passed | run_total 33.331 s, frame_width 640, frame_height 480, frame_bytes 614400 B, isochronous_slices_per_frame 230 |
| `1797230093063200088-b97a5522` | 2026-12-14 | 3-1 | `e9ca9fdb63af` | returned | passed | run_total 48.632 s, frame_width 640, frame_height 480, frame_bytes 614400 B, isochronous_slices_per_frame 230 |
| `1797263931740738906-f156f33a` | 2026-12-14 | 3-1 | `55f226e0677c` | returned | passed | run_total 178.708 s, frame_width 640, frame_height 480, frame_bytes 614400 B, frames 4 |
| `1797266169341284703-50787437` | 2026-12-14 | 3-1 | `a7595cd862d9` | returned | passed | run_total 74.396 s, frames 4, modes 34 |
| `1797268058395008246-8dc6df9e` | 2026-12-14 | 3-1 | `e25cc3575b4d` | returned | passed | run_total 60.499 s, frames 2 |
| `1797268195448166869-07c4e151` | 2026-12-14 | 3-1 | `5fe229402c1b` | watchdog-reset | inconclusive | run_total 45.095 s |
| `1797270054522822201-04e45722` | 2026-12-14 | 3-1 | `0e480413d831` | returned | inconclusive | run_total 60.743 s, overruns 257, events_success 18469, events_short 46809 |
| `1797271210922995182-7f1d1852` | 2026-12-14 | 3-1 | `df9fff0be862` | returned | passed | run_total 48.537 s, overruns 0, frames 4 |
| `1797271342483293493-2be26cc0` | 2026-12-14 | 3-1 | `d2559405c849` | watchdog-reset | failed | run_total 41.777 s |
| `1797271401636214428-f4ceccce` | 2026-12-14 | 3-1 | `d2559405c849` | watchdog-reset | failed | run_total 44.792 s |
| `1797271593800000911-953551d7` | 2026-12-14 | 3-1 | `d91e11e3e792` | returned | passed | run_total 51.399 s, frames 4 |
| `1797789738527875870-cdafeb12` | 2026-12-20 | 3-1 | `aad29412bd21` | returned | passed | frames_before_unplug 1080, absent_span 5.833 s, frames_after_replug 60, slice_mismatches 0, refused_releases 0, run_total 78.555 s |
| `1797790985772180228-bb001f17` | 2026-12-20 | 3-1 | `aad29412bd21` | returned | passed | frames_before_unplug 1500, absent_span 4.286 s, frames_after_replug 60, slice_mismatches 0, refused_releases 0, run_total 90.953 s |
| `1797791085085270603-a0df5066` | 2026-12-20 | 3-1 | `aad29412bd21` | returned | passed | frames_before_unplug 1147, absent_span 5.452 s, frames_after_replug 60, slice_mismatches 0, refused_releases 0, run_total 84.888 s |
| `1797791177406914720-56244360` | 2026-12-20 | 3-1 | `aad29412bd21` | returned | passed | frames_before_unplug 1752, absent_span 26.158 s, frames_after_replug 60, slice_mismatches 0, refused_releases 0, run_total 126.651 s |
| `1797791312486296719-2cec1120` | 2026-12-20 | 3-1 | `aad29412bd21` | returned | passed | frames_before_unplug 766, absent_span 5.933 s, frames_after_replug 60, slice_mismatches 0, refused_releases 0, run_total 72.312 s |
| `1797791393009154628-310f089d` | 2026-12-20 | 3-1 | `aad29412bd21` | returned | passed | frames_before_unplug 1719, absent_span 3.967 s, frames_after_replug 60, slice_mismatches 0, refused_releases 0, run_total 102.442 s |
| `1797791610197313000-702ae108` | 2026-12-20 | 3-1 | `8e2e7618cdda` | returned | passed | attach_after_start 0.578 s, events 17, dropped 0, run_total 57.199 s |
<!-- evidence-table:end -->
