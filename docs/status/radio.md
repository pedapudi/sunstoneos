# Wi-Fi and Bluetooth

**Status.** Implemented and board-demonstrated across Wi-Fi and Bluetooth profiles.

The shared radio owner runs the AIC8800D80 over SDC1 (SDIO). It brings up the module, uploads firmware, and operates both the Wi-Fi station and the Bluetooth controller. In the default build, the owner runs in the Cortex-A55 pool for movable services, and radio interrupts arrive on core 0. Interrupts, work publication, and deadlines wake the owner. The OS links the optional radio service in every image unless disabled at build time. A network call, radio status call, or Bluetooth open starts it. Wi-Fi joins a configured network and serves [the network task](../network-task.md) through [the station stages](../designs/radio-service-stages.md).

The Bluetooth controller uses UART1 at 3.125 Mbaud by default. Measurement builds can override `SUNSTONE_A733_BLUETOOTH_UART_BAUD`. For headset input, the OS acts as the HFP (Hands-Free Profile) Audio Gateway and the headset acts as the Hands-Free unit. See [the Bluetooth interfaces](../bluetooth-native.md) and [audio results](audio.md).

Board runs have completed radio power-up, SDIO enumeration, 200 MHz SDR104 tuning, firmware start, binding, passive scanning, WPA2-PSK association with CCMP, IPv4 addressing, TCP traffic, and SSH. The controlled port opens after the four-way handshake and key installations. The Crypto Engine (CE) true random-number generator supplies entropy for bring-up only. Production entropy qualification remains open. Successful returning Wi-Fi runs include shutdown readbacks for the fitted module.
[Owner placement](../designs/service-placement.md) · [Wi-Fi implementation](../radio-wifi.md) · [Board records](../evidence/radio.jsonl)

## Capabilities

| Capability | Status | Key figure | Evidence or design |
| --- | --- | --- | --- |
| Rail and pin guard, power-on, SDIO enumeration, chip identity, firmware upload, and runtime start | board-demonstrated | Four-bit 25 MHz bootstrap and both SDIO function identities | [radio.md](../radio.md), [records](../evidence/radio.jsonl) |
| SDIO at 200 MHz SDR104 | board-qualified | Sustained traffic after CMD19 tuning | [Platform](../radio-platform.md), [Data](../radio-data.md) |
| Passive Wi-Fi scan with shutdown and return | board-demonstrated | One scan listed 22 access points on 2.4 GHz | [records](../evidence/radio.jsonl) |
| CE TRNG entropy for bring-up (unqualified) | board-tested, unqualified | 32 bytes in about 4 ms | [radio-entropy.md](../radio-entropy.md), [records](../evidence/radio.jsonl) |
| Wi-Fi association with WPA2-PSK (CCMP), keys installed, port opened, orderly shutdown, and return | board-demonstrated | Protected link 0.424 s after the connect request | [design](../designs/radio-service-stages.md), [record 1794751437798567373-be2dcf1b](../evidence/radio.jsonl) |
| Card boot to a reachable network on port 3-3 | board-measured | 2.97 s from reset with a remembered channel, including 115 ms for the scan and 151 ms from association to DHCP ACK | [Boot timeline](../designs/card-boot.md#the-boot-timeline-records-each-handover), [record 1797817209169266198-e3fe4edd](../evidence/radio.jsonl) |
| IPv4, DHCP, and first DNS lookup | board-demonstrated on lwIP | One query sent 5 ms after the lease and answered 30 ms later | [record 1797062329099425729-5f925144](../evidence/radio.jsonl) |
| Reassociation after a deliberate station disconnect | Board-demonstrated with test images | TCP returned in 2.506 s and received 90 MB without board receive drops. In a separate run a [fresh SSH command](ssh.md) returned in 2.619 s. | [TCP](../evidence/radio.jsonl), [SSH](../evidence/ssh.jsonl) |
| Driver-level UDP exchange | board-demonstrated | Confirming and nonconfirming cases both returned | [record 1796887249468929017-7b9c28ea](../evidence/radio.jsonl) |
| TCP receive from a public HTTP source (stage limit 7) | board-tested | 90 MB at 253.2 Mbit/s with zero board receive drops | [HTTP control](#the-local-download-measures-loss-on-the-hosts-uplink) |
| TCP download from the local measurement host | board-tested, limited by loss on the host uplink | 36.5 Mbit/s unpaced and about 16.4 Mbit/s during socket pacing tests | [Local download](#the-local-download-measures-loss-on-the-hosts-uplink) |
| Bluetooth controller over UART1 H4 (HCI Reset and identification on `OS_SERVICE_BLUETOOTH`) | board-qualified | 3.125 Mbaud default (`SUNSTONE_A733_BLUETOOTH_UART_BAUD`), Core 5.4 controller identified in 38 ms at 1.5 Mbaud and 60 ms at 3.125 Mbaud | [design](../designs/bluetooth-bringup.md), [records](../evidence/radio.jsonl) |
| BR/EDR inquiry and passive LE scan (`ss_ble_scan` for LE, `ss_classic_connect_discovered` for Classic) | board-qualified | 16 LE advertisers in a 10.24 s scan | [design](../designs/bluetooth-bringup.md), [records](../evidence/radio.jsonl) |
| Bluetooth LE central link and GATT operations (`include/sunstone_ble.h`, no controller-to-host flow control because the controller refuses Host Buffer Size) | board-qualified | Connected in 67 ms, 300-byte read in 201 ms at a 50 ms interval, 35 of 100 notifications dropped and counted during a held ring while the link stayed active | [design](../designs/bluetooth-le-api.md), [records](../evidence/radio.jsonl) |
| Bluetooth LE peripheral with legacy advertising and a declared GATT server | board-qualified | One BlueZ central discovered five characteristics, read 300 bytes, wrote stored and deferred values, and received a notification and a confirmed indication | [design](../designs/bluetooth-le-api.md#peripheral), [records](../evidence/radio.jsonl) |
| Bluetooth LE Secure Connections (central and peripheral), bond reload, and HID-over-GATT | board-qualified with emulated peers | One keyboard report and one mouse report on each of two encrypted links, second link restored from a RAM-backed FAT32 file, Just Works peripheral pairing verified | [Security and HID design](../designs/bluetooth-le-api.md#security), [records](../evidence/radio.jsonl) |
| Bluetooth LE receive processing and FIFO batching on core 0 | board-measured with an emulated GATT peer | At 3.125 Mbaud, 100 ordered notifications delivered 157,222 payload bytes/s without drops and 23.792 µs maximum framing-to-application latency | [measurement design](../designs/bluetooth-uart-events.md#a-measurement-build-times-the-bluetooth-owner-on-core-0), [records](../evidence/radio.jsonl) |
| Bluetooth LE data length extension and 2M PHY | board-qualified with an emulated GATT peer | Central held 13.75 ms with 251 link-layer octets and 2M PHY both ways, verifying 64 KiB at 135,213 RX and 131,877 TX payload bytes/s | [LE design](../designs/bluetooth-le-api.md#central), [records](../evidence/radio.jsonl) |
| Simultaneous LE central links | board-qualified with two distinct peers | Two ATT links overlapped for 324.785 ms with three paired operations and zero drops at 13.75 ms (later 50 ms on the BlueZ peer) | [fixture](../designs/bluetooth-le-api.md#concurrent-link-fixture), [records](../evidence/radio.jsonl) |
| Bluetooth bonds on FAT32 | LE board-qualified on 3-3, Classic host-tested | LE restore read one 52-byte bond file from the SD data partition with zero card writes | [LE design](../designs/bluetooth-le-api.md#the-application-stores-bonds-and-ccc-updates), [Classic design](../designs/bluetooth-classic-api.md), [records](../evidence/radio.jsonl) |
| Bluetooth Classic SSP and SPP | board-qualified with the BlueZ serial fixture | P-256 Just Works and encrypted RFCOMM received 512 KiB at 201,021 payload bytes/s with 1,012-byte frames and 3.125 Mbaud UART | [design](../designs/bluetooth-classic-api.md), [records](../evidence/radio.jsonl) |
| Bluetooth AVRCP controller, Classic HID host, A2DP source, and A2DP sink | board-qualified with emulated peers | AVRCP Play verified, 94-byte HID descriptor plus keyboard and gamepad reports verified, four 48 kHz joint-stereo SBC frames (332 bytes) verified in both A2DP roles | [design](../designs/bluetooth-classic-api.md#audio-and-media-controls), [records](../evidence/radio.jsonl) |
| Bluetooth HFP gateway with CVSD and mSBC voice capture | board-qualified with an emulated Hands-Free unit | Four AT exchanges and 512 contiguous 8 kHz CVSD samples of a 500 Hz tone with zero loss, plus two 1,024-sample 16 kHz mSBC captures and CVSD reconnect on 3-1 | [Classic design](../designs/bluetooth-classic-api.md#hands-free-audio-capture-over-the-radio-owner), [Voice design](../designs/bluetooth-voice-recognition.md), [Records](../evidence/bluetooth-voice-recognition.jsonl) |
| WPA3 SAE association and physical headset interoperability | open | SAE arithmetic host-checked only | [Open work](#open-work) |

## Bluetooth fault handling and concurrency

Each LE scan command has a two-second deadline including time spent waiting for a command credit. If disable cannot complete, the owner starts controller recovery, which can interrupt other Bluetooth links. If teardown retains the port, the service fails and leaves the hardware alone. [checks/bt-restart.py](../../checks/bt-restart.py) verifies cancellation, credit loss, a scan posted during failure, and shutdown with a suspended caller.

On port 3-3 with Wi-Fi idle, an injected host dispatch fault after scan disable triggered one controller reopen in 1.110 s (including the first scan), and a second passive scan succeeded in 100.475 ms ([record `1797920399230839474-6037ddf3`](../evidence/radio.jsonl)). With command credit withheld during scan enable, the owner reported status 31 after 2.006 s, and a fresh passive scan succeeded in 100.626 ms without restarting the controller (11 bytes sent on the first request, all 23 bytes on the second, [record `1797924684646958123-c75fbb9d`](../evidence/radio.jsonl)). Loss of the HCI link and cancellation during Wi-Fi traffic remain open.

In a 600 s HFP check on port 3-3 with an emulated peer, two 30 s Wi-Fi uploads overlapped voice activations while the link stayed up, reporting 14 loss markers, zero lost or dropped frames, and a 142.6 ms longest frame gap ([record `1797215213982103829-768eeafd`](../evidence/one-os-image.jsonl)). Real headset behavior remains open.

Host models cover the following edge cases that still need physical peers.

- **HFP teardown.** [apps/os/bluetooth-classic-hfp.c](../../apps/os/bluetooth-classic-hfp.c) discards queued voice packets when the control channel breaks while keeping PCM already delivered to a reader, ends capture if the audio link drops, retries after timeout, and waits for the peer after setup refusal ([HFP gateway](../bluetooth-hfp.md)).
- **LE events and TCP closure.** [The LE host model](../designs/bluetooth-le-api.md#requests-in-events-out) verifies events arriving during wait registration and draining a final scan result before reporting controller failure. [TCP checks](../network-tcp.md) verify half-closed requests, socket release without peer close, `SS_TCP_EOF` on orderly closure, and `-1` on failure.
- **Classic A2DP, AVRCP, and TCP accept.** [checks/bt-classic-owner.c](../../checks/bt-classic-owner.c) covers peer A2DP closure during send and sink reopen at a new sample rate. [checks/bt-avrcp.c](../../checks/bt-avrcp.c) checks the 100 ms L2CAP reply deadline against a credit arriving at 101 ms. [checks/board-radio.c](../../checks/board-radio.c) verifies that a pending TCP accept returns an empty result on Wi-Fi drop before a later close retires the listener.

## Provisioning and status

A provisioned card can join Wi-Fi on boot for SSH. Without a saved network, the serving station waits until `wifi join` or USB setup adds one. The SSH commands `wifi` and `net` report association and IPv4 address state separately. `wifi` also reports retry and authentication counts, channel, link rate with its measurement context, and the last firmware disconnect reason (cleared on beacon loss, which carries no reason code). [Board setup](../designs/board-setup.md) · [Status formatter](../../apps/os/wifi-status.c)

USB and SSH share [apps/os/wifi-settings.c](../../apps/os/wifi-settings.c) under the settings lock from the card update through the radio reply ([checks/console-setup.c](../../checks/console-setup.c)). The radio owner publishes association and address changes together, and USB `net` reports SSH listener state and startup errors. A bound listener can outlive the current DHCP lease, so clients must check the active address before connecting.

Host checks cover the following recovery behaviors that still need a controlled physical access point or physical headset.

- **Link loss and key renewal.** The [radio owner](../../apps/os/board-radio.c) drains unclaimed firmware events so a full queue cannot block a disconnect. If key renewal closes the data port, it withdraws the address before serving socket requests even when firmware still reports a secure link. [Host checks](../../checks/board-radio.c) cover this path. A fresh SSH command after an external access point outage remains unverified.
- **Lease changes.** On DHCP renewal with the same IPv4 address and a new subnet or gateway, [checks/net-task.c](../../checks/net-task.c) keeps existing connections open and resolves ARP for the new gateway. The same host check switches DHCP servers during rebinding and verifies that the next renewal goes to the replacement. On address expiry or change, the stack drops incomplete IPv4 fragments, pending ARP packets, and queued control frames, then retries waiting UDP sends. If DHCP client allocation fails after reassociation, the network task retries with 125 ms and 250 ms backoff ([network-task.md](../network-task.md)).
- **Profile fallback and double link loss.** After a connection refusal or failed handshake, the radio delays retries for that profile and scans for other saved networks, sleeping until the earliest retry when all profiles wait ([checks/board-radio-status.c](../../checks/board-radio-status.c)). If the link drops again between authorization and network startup, [checks/board-radio.c](../../checks/board-radio.c) retires keys as soon as the last transfer drains, even if no further interrupt arrives. The scan finds the access point on its new channel.
- **Last-join persistence.** The [radio model](../../checks/board-radio-status.c) retries a refused save on the next join with the same lease. The [FAT32 model](../../checks/storage-service.c) checks recovery after a queued replacement fails and verifies that an identical [saved hint](../wifi-credentials.md#what-the-board-remembers-of-its-last-join) costs no sector writes.
- **Classic discovery.** [Classic discovery](../designs/bluetooth-classic-api.md) reports named peers and paging data with host coverage for multiple responders, cancellation, and alternate headset selection.

## The local download measures loss on the host's uplink

The Linux measurement host's Wi-Fi uplink limits LAN downloads through the access point. Unpaced transfers delivered 36.5 Mbit/s with 354 retransmitted TCP segments. Host counter snapshots showed 1.57% retransmitted bytes across live Internet TCP connections (554,763 retransmitted segments out of about 37.6 million since boot) and 181 wireless frames failed after link-layer retries, matching loss on the host's outbound path ([radio-data.md](../radio-data.md), [evidence](../evidence/radio.jsonl)).

Socket pacing tests with the same board image measured about 22 Mbit/s median pacing rate and 1.6% sender retransmissions, with zero time limited by the board receive window or host send buffer.

| Socket cap (Mbit/s) | Delivered (Mbit/s) | Median and maximum sampled TCP pacing (Mbit/s) | Sender retransmissions / data segments |
| --- | --- | --- | --- |
| 240 | 16.44 | 22.1 / 127.3 | 149 / 9,070 |
| 320 | 16.25 | 21.7 / 93.5 | 143 / 8,794 |

With a 1,448-byte TCP payload, 6.4 ms round trip, and 1.6% loss probability, the [Mathis et al.](https://doi.org/10.1145/263932.264023) Reno model predicts `(1,448 × 8 / 0.0064) × 1.22 / √0.016 ≈ 17.5 Mbit/s`, close to the paced 16.4 Mbit/s. Unpaced transfers used [CUBIC](https://www.rfc-editor.org/rfc/rfc9438.html), which grows its congestion window faster than Reno.

Bypassing the measurement host's uplink with a public HTTP source, the board received 90 MB in 2.843 s (253.2 Mbit/s) with zero board receive drops using the same SunstoneOS TCP and SDIO code ([record `1796974807383920394-e66335a3`](../evidence/radio.jsonl)).

## Owner cost and PHY mode

The radio owner services Bluetooth only when an interrupt, work publication, or deadline arrives. Wi-Fi owner checks take about 1.5 µs of a 45 µs profiled pass. With Bluetooth started and idle, a 90 MB download occupied 39.5% of the phase on the core-5 owner, leaving CPU headroom at full download speed ([records](../evidence/radio.jsonl)).

VHT (802.11ac) with station power save off is the default. HE (802.11ax) stays selectable for measurements because its throughput and stalls depend on firmware and access point behavior ([PHY measurements](../radio-wifi.md#the-station-associates-with-vht-not-he-by-default)).

## Open work

1. Qualify card-interrupt delivery on the board after an empty SDIO status read (host check `checks/event-misc-sdio.py --transport-only`).
2. Qualify territory-enabled wildcard probes with an RF capture to confirm listen-only channels stay passive, measure radiated power with the fitted antenna, and qualify the multi-channel remembered scan across multiple access points and a channel move.
3. Exercise external access-point link loss, channel-move fallback, DHCP lease renewal, and fresh SSH connections on a controlled access point ([recovery design](../designs/radio-service-stages.md#link-loss-and-reassociation)).
4. Qualify CMD11 1.8 V voltage switching on an SDIO card that requires it (the fitted AIC8800D80 already boots at 1.8 V and reaches SDR104 without CMD11). See [radio-platform.md](../radio-platform.md).
5. Complete WPA3 SAE external authentication, protected management frames, and SAE association ([radio-security.md](../radio-security.md)).
6. Qualify production CE entropy, key-state observations, sustained receive deadlines, broader RF modes, coexistence, fault recovery, and physical headset interoperability.
7. Qualify physical LE keyboards and mice.
8. Establish 7.5 ms LE connection intervals (the AIC8800D80 currently applies 13.75 ms for 7.5 ms requests in both roles).

## Evidence

Board runs live in `docs/evidence/radio.jsonl` and `docs/evidence/bluetooth-voice-recognition.jsonl` (design in [bluetooth-voice-recognition.md](../designs/bluetooth-voice-recognition.md)). Inspect the tables with `tools/evidence.py table radio` and `tools/evidence.py table bluetooth-voice-recognition`, and add new runs with `tools/evidence.py add`.
