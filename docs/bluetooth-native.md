# Native Bluetooth on the Orange Pi Zero 3W

The FreeRTOS radio owner task drives both Bluetooth host stacks (Low Energy and
Classic) alongside the Wi-Fi station on the shared AIC8800D80 wireless module.
The module firmware starts over Secure Digital Input Output (SDIO) and must
confirm that its Bluetooth patch is running before the radio owner opens
Universal Asynchronous Receiver-Transmitter 1 (UART1). The firmware receives
its Bluetooth baud rate during SDIO startup, before Host Controller Interface
(HCI) traffic begins.

UART1 carries HCI commands, events, and data using H4 framing (a one-byte
packet type prefix before each HCI packet) with hardware Request to Send and
Clear to Send (RTS/CTS) flow control at 3.125 Mbaud by default. The owner
leases UART1 pins PG6 through PG9 and wake pins PM3 and PM4, resets and
identifies the controller, and configures it for whichever Bluetooth host stack
the application declared. In the default OS build (`SUNSTONE_RADIO=ON` and
`SUNSTONE_BLUETOOTH=ON`), every image links the controller and profile workers.
The service starts automatically when an image links a Bluetooth declaration
(`ss_ble` or `ss_bluetooth_classic`) or on the application's first Bluetooth
call. See [the OS build](../cmake/sunstone-os-core.cmake) and
[the controller service](../apps/os/bluetooth.c).

## Application interfaces

- **Bluetooth Low Energy (LE).** Applications declare central or peripheral
  roles, link storage, and event queue capacity, then post nonblocking requests
  and read tagged events. The host implements scanning, legacy advertising,
  Generic Attribute Profile (GATT) client and server operations, and LE Secure
  Connections. Applications store and load persistent bond files in their own
  task. The Human Interface Device over GATT Profile (HOGP) client in the
  software development kit (SDK) runs on the application task
  ([LE application interface](designs/bluetooth-le-api.md)).
- **Bluetooth Classic (Basic Rate and Enhanced Data Rate, BR/EDR).**
  Applications declare the profiles they need and supply event and payload
  storage. A connection request can target a specific peer address or select
  the strongest peer advertising a service universally unique identifier (UUID)
  through Classic inquiry. The host implements Secure Simple Pairing (SSP),
  Serial Port Profile (SPP), Classic Human Interface Device (HID) host,
  Advanced Audio Distribution Profile (A2DP) source and sink, Audio/Video
  Remote Control Profile (AVRCP) controller, and the Hands-Free Profile (HFP)
  Audio Gateway ([Classic application interface](designs/bluetooth-classic-api.md)).
- **Headset microphone.** The HFP Audio Gateway uses an encrypted Classic link
  for AT control commands and a Synchronous Connection-Oriented (SCO) or
  Enhanced SCO (eSCO) link for signed pulse-code modulation (PCM) microphone
  capture. The SDK delivers 8 kHz or
  16 kHz microphone PCM and supports voice-recognition activation while
  transmitting silence in the uplink direction
  ([headset audio transport](bluetooth-audio.md)).

When an application declares both LE and Classic hosts, both share one HCI
command slot, one H4 transmit path, and one receive stream. The Classic host
steps the shared transport and passes each received record to the LE host
first, which consumes LE events and packets before Classic inspects the
remainder. The AIC8800D80 reports separate Asynchronous Connection-Less (ACL)
transmit credits for LE and Classic and separate credits for synchronous audio.

A UART1 interrupt request (IRQ), an application request, or an active protocol
deadline wakes the radio owner. Applications can query controller identity,
traffic counts, and restart history through `ss_bluetooth_status`, and can read
the UART1 interrupt-to-service wait histogram through `ss_bluetooth_irq_wait`
([include/sunstone_app.h](../include/sunstone_app.h)). Application posts and
UART1 interrupts set separate bits (`TASK_PENDING` and `IRQ_PENDING`) in the
owner's pending word, so only actual UART1 interrupts contribute samples to the
wait histogram. Because `ss_bluetooth_irq_wait` reads each histogram bin and
maximum independently with relaxed atomic loads, an interrupt serviced during
the read can appear in part of the snapshot.

During shutdown, the owner disconnects LE links first, then retires the Classic
host and closes UART1. On a recoverable failure after the controller has
already reached the ready state, the owner closes UART1, delivers terminal
events for open links, waits 1 s, and restarts the controller from HCI Reset.
If UART1 teardown fails to drain or release resources, the owner retains the
port and blocks normal retirement. A radio bring-up failure before UART1 opens
ends the Bluetooth service with `SS_BLUETOOTH_FAILED`. See `os_bluetooth_poll`
and `teardown` in [apps/os/bluetooth.c](../apps/os/bluetooth.c).

## Board evidence and qualification

Board runs in [docs/evidence/radio.jsonl](evidence/radio.jsonl) cover UART1
identification, both LE roles, encrypted HID-over-GATT and Classic HID with
emulated peers, and the Classic SPP, A2DP, AVRCP, and HFP fixtures. LE bond
restore across separate runtime launches on port 3-3 replayed encrypted HID
with zero microSD writes (`1796967858319896069-d6161329`). The
[Bluetooth board checks](bluetooth-check.md) specify the host peer tools and
return verification rules. The
[native host checks](evidence/bluetooth-native.jsonl) cover the lower protocol
layers in software, and the
[headset audio evidence](bluetooth-audio.md#source-and-validation-scope)
records the BlueZ Continuously Variable Slope Delta (CVSD) and modified
Sub-Band Codec (mSBC) runs.

Physical keyboards, mice, and headsets remain open for hardware qualification
through the SDK. Headset qualification must verify live microphone capture and
reconnection, then repeat with concurrent Wi-Fi traffic and LE input while
measuring UART1 service delay and audio loss.
