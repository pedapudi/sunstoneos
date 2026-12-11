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
(record `usb-session-takeover-r9-v3`). On port 3-1, with TYPEC24 physically
empty, the source-disabled control, a one-second VBUS pulse and a ten-second
VBUS hold return normally; VBUS rises within 6.8 ms and falls within 2.0 ms
(records in the table below). Loaded-port operation and attached
peripherals remain unqualified.

The empty-port inventory on 3-1 found zero devices and left xHCI stopped.
MaxSlots and MaxPorts remain unmeasured until a device is attached
(entry `1796938843694057933-114428e9`).

## Capabilities

| Capability | Status | Key figure | Evidence or design |
| --- | --- | --- | --- |
| USB0 takeover from the ROM device session (port 3-3) | qualified on the board | exchange of 40 bytes sent, 1 packet received | [design](../designs/usb-session-takeover.md), `usb-session-takeover-r9-v3` |
| Type-C source-disabled control, one-second VBUS pulse, ten-second VBUS hold (port 3-1, TYPEC24 empty) | qualified on the board | VBUS rise at most 6.8 ms, fall at most 2.0 ms | [usb.jsonl](../evidence/usb.jsonl) |
| Host classes: HID, BOT sector reads, serial bridges, UVC, UAC1 microphone | host-tested | 640 by 480 YUYV at 30 frames/s needs 18.432 MB/s | [design](../designs/usb-host-classes.md) |
| Registered host and Type-C retirement | empty port qualified on the board (port 3-1); started controller host-tested | one shared three-second return deadline | [owner audit](../designs/failure-return-audit.md), [usb.jsonl](../evidence/usb.jsonl) |
| Loaded-port operation, attached peripherals, higher modes | open | none | open work 1 to 6 |

## Open work

1. Qualify the registered return path with a device attached. The `usb-host` board profile in `tools/session-facts.json` pins the launch admission facts with their sources; `tools/session.py build --device-profile usb-host` (keyboard) or `usb-camera` (webcam) selects it. The FUSB302 Device ID and the DWC_usb31 release are read from the hardware, not pinned. On 3-1 with TYPEC24 empty, entry `1796755470812831084-aaa770a3` admitted the session, started the USB2 host, Type-C and GPIO power owners, read Device ID 0x81, reached ATTACH and returned through the registered USB return with VBUS off. In one second with the provider waiting on its toggle interrupt the three owners woke 1, 0 and 0 times; before, the Type-C and power owners woke at the 1 ms tick and the host every 50 µs. USB0 does not run in a returning session. The empty-port run stops before xHCI starts; started-controller retirement needs an attached device: `apps/usb-webcam` checksums one UVC frame and returns, and its session is admitted. Gen1 needs at least 900 mA plus image-bound COMB0 and topology authority.
2. Qualify physical devices, DMA visibility, interrupt delivery, source current and cutoff, sustained traffic, capture contents and continuity, serial flow control and overruns, repeated attachment and recovery. An overloaded output may stay above the controller threshold, so VBUS loss does not always reveal an overload.
3. Qualify physical cold start, fabric and security ownership, and wider USB1, USB2 and DWC3 operation.
4. Close the real-time gaps in the [real-time audit](driver-realtime-audit.md): a bounded privileged serial submission interface, more than one outstanding TX per endpoint, a connected IRQ wake path for the JPEG variant, and physical timing and idle current.
5. Complete native exact-mode selection, shared application-kit lifecycle binding and verified stream stop; the compatibility camera API still serves current applications.
6. Add wider classes, isochronous OUT, higher SuperSpeed modes, PD, VCONN, role swaps and applicable alternate modes.
7. Resolve the device-class overlap files: `apps/os/client.c`, `drivers/usb/host/uvc-camera.c`, `include/sunstone_uvc_camera.h`, `checks/device-classes-usb.c` and `checks/device-classes-usb.py`.

## Host and Type-C

**Board-qualified scope:** With TYPEC24 empty on port 3-1, the admitted host session starts the USB2 host, Type-C and GPIO power owners, which then sleep on their events, and returns through the registered USB return (open work 1). Attached devices are unqualified.

TYPEC24, the USB-C and DisplayPort connector, requires a USB-C adapter or hub. The native stack supplies Type-C ownership, USB2 and selected Gen1 profiles, bounded hubs, HID, BOT sector reads and recovery, serial bridges, UVC and UAC1 microphone capture. Hot-plug inside an admitted adapter or hub connection is implemented; removing TYPEC24 requires a new source session. The runner accepts finite `usb-class` probes through the watchdog marker, quiescence hook and normal-return receipt. The OS has registered host drain and Type-C stop under the returning lifetime; their physical qualification still depends on the admitted topology and source-power facts. Image hashes and superseded queue entries are in [the image guide](../usb-host-images.md). See [host USB](../usb2-host.md) and [Type-C](../typec.md).

## Evidence

Designs: [USB0 takeover](../designs/usb-session-takeover.md) (`docs/evidence/usb-session-takeover.jsonl`) and [host classes](../designs/usb-host-classes.md).

Board results are records in `docs/evidence/usb.jsonl`; add one with `tools/evidence.py add`. Earlier prose evidence is in [the historical log](../history/status-usb-20261101.md).

<!-- evidence-table:begin -->
35 records in `docs/evidence/usb.jsonl`; run `tools/evidence.py sync` to regenerate this table.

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
<!-- evidence-table:end -->
