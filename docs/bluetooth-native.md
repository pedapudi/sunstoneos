# Native Bluetooth on the Orange Pi Zero 3W

The FreeRTOS radio owner runs both Bluetooth hosts and the Wi-Fi station. The
AIC8800D80 firmware starts over SDIO and must confirm its Bluetooth patch
before the owner opens UART1. The firmware takes its UART rate at startup.
UART1 carries HCI commands, events and data in H4 framing with RTS/CTS at
3.125 Mbaud by default. The owner leases PG6–PG9 and PM3/PM4, resets and
identifies the controller, then configures it for the declared host. The
service starts with a linked Bluetooth declaration or on first use. The OS
build links the controller and profile workers into every image.
See [the build](../cmake/sunstone-os-core.cmake) and
[the controller service](../apps/os/bluetooth.c).

## Application interfaces

- **Bluetooth Low Energy (LE).** Applications declare central or peripheral
  roles, link storage and event capacity, then post operations and consume
  events. The host implements scanning, advertising, GATT client and server,
  and LE Secure Connections. Applications own persistent bond files. The
  SDK's HID-over-GATT client runs on the application task.
  [LE application interface](designs/bluetooth-le-api.md)
- **Bluetooth Classic (BR/EDR).** Applications declare profiles and their
  storage. A request can name a peer directly or select one by advertised
  service UUID through Classic inquiry. The host implements Secure Simple
  Pairing, Serial Port Profile, HID host, A2DP source and sink, AVRCP controller
  and the Hands-Free Profile audio gateway.
  [Classic application interface](designs/bluetooth-classic-api.md)
- **Headset microphone.** The gateway uses the encrypted Classic link for
  control and a synchronous connection for signed PCM capture. The active SDK
  reports microphone PCM and can activate voice recognition. The gateway
  sends silence in the reverse direction.
  [Headset audio transport](bluetooth-audio.md)

With both hosts declared, they share the same HCI command owner, H4 transmit
path and receive stream. The LE host consumes its own events and packets
first. The board controller reports separate ACL credits for LE and Classic,
and separate credits for synchronous audio. A UART interrupt, an application
post or a scheduled deadline wakes the owner. The application can read
controller state and restart details through `ss_bluetooth_status` and UART
interrupt-to-service counters through `ss_bluetooth_irq_wait`. Application
posts currently share the flag that the owner uses to count interrupts and
can add samples using the previous interrupt timestamp. Use a separate
interrupt witness before treating these counters as a timing measurement.
[Application header](../include/sunstone_app.h)

The owner ends LE links before retiring Classic and closing the port. On a
recoverable controller failure it closes the port, publishes terminal events
for the old links and restarts after a delay. An uncertain teardown retains
the resources and blocks normal retirement. A failed radio bring-up ends the
controller service before UART1 opens. See `os_bluetooth_poll` and
`teardown` in [the controller service](../apps/os/bluetooth.c).

## Board evidence and qualification

The [radio evidence](evidence/radio.jsonl) covers UART identity, both LE roles,
encrypted HID-over-GATT and Classic HID using emulated devices, and the Classic
serial and media fixtures. LE bond restore across fresh runtime launches on
port 3-3 replayed encrypted HID with zero card writes
(`1796967858319896069-d6161329`). The
[Bluetooth board checks](bluetooth-check.md) define the peer witnesses and
normal-return checks. The [native host checks](evidence/bluetooth-native.jsonl)
cover the lower layers in software. The [headset audio evidence](bluetooth-audio.md#source-and-validation-scope)
records the scope of the BlueZ CVSD and mSBC demonstrations.

Qualify physical keyboards, mice and headsets through the SDK. For headsets,
measure both capture and reconnect, then repeat with concurrent network
traffic and LE input while recording UART service delay and audio loss.
