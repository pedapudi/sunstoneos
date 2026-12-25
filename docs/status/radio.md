# Wi-Fi and Bluetooth

**Status: implemented.**

The shared radio owner runs the AIC8800D80 over SDC1. It brings up the module,
uploads firmware and runs the Wi-Fi station and Bluetooth controller. In the
default build, the owner runs in the A55 pool for movable services and radio
interrupts arrive on core 0. Interrupts, work publication and deadlines wake
the owner. The OS links the optional radio service in every image. A network call, radio status call,
or Bluetooth open can start it. Wi-Fi joins a configured network and serves
the [network task](../network-task.md) through the
[station stages](../designs/radio-service-stages.md).

The Bluetooth controller uses UART1 at 3.125 Mbaud by default. Measurement
builds can override `SUNSTONE_A733_BLUETOOTH_UART_BAUD`. For headset input,
the OS acts as the HFP Audio Gateway and the headset as the Hands-Free unit.
See the [Bluetooth interfaces](../bluetooth-native.md) and [audio results](audio.md).

The board has completed radio power-up, SDIO enumeration, firmware start,
binding, passive scan, WPA2-PSK with CCMP, IPv4 addressing and network traffic.
The controlled port opens after the four-way handshake and key installations.
The CE random-number generator supplies entropy for bring-up only.
`entropy_qualified()` still refuses production use. The successful returning
Wi-Fi runs include shutdown readbacks for the fitted module.
[Owner placement](../designs/service-placement.md) · [Wi-Fi implementation](../radio-wifi.md) · [Board records](../evidence/radio.jsonl)

## Capabilities

| Capability | Status | Key figure | Evidence or design |
| --- | --- | --- | --- |
| Rail and pin guard, power-on, SDIO enumeration, chip identity, firmware upload and runtime start | board-demonstrated | Four-bit, 25 MHz bootstrap and both SDIO function identities | [radio.md](../radio.md), [records](../evidence/radio.jsonl) |
| Passive Wi-Fi scan with shutdown and return | board-demonstrated | One scan listed 22 access points on 2.4 GHz | [records](../evidence/radio.jsonl) |
| CE TRNG entropy for bring-up (unqualified) | board-tested, unqualified | 32 bytes in about 4 ms | [records](../evidence/radio.jsonl) |
| Wi-Fi association with WPA2-PSK (CCMP), keys installed, port opened, orderly shutdown and return | board-demonstrated | Protected link 0.424 s after the connect request | [design](../designs/radio-service-stages.md), [record 1794751437798567373-be2dcf1b](../evidence/radio.jsonl) |
| Card boot to a reachable network on port 3-3 | board-measured | 2.97 s from reset with a remembered channel, including 115 ms for the scan and 151 ms from association to DHCP ACK | [Boot timeline](../designs/card-boot.md#the-boot-timeline-records-each-handover), [record 1797817209169266198-e3fe4edd](../evidence/radio.jsonl) |
| IPv4, DHCP and first DNS lookup | board-demonstrated on lwIP | One query sent 5 ms after the lease and answered 30 ms later | [record 1797062329099425729-5f925144](../evidence/radio.jsonl) |
| Reassociation after a deliberate disconnect | board-demonstrated with a stage-7 fixture | TCP connected again after 2.506 s and received 90 MB with zero board receive drops | [record 1797062392692812435-fb8305e1](../evidence/radio.jsonl) |
| Driver-level UDP exchange | board-demonstrated | Confirming and nonconfirming cases both returned | [record 1796887249468929017-7b9c28ea](../evidence/radio.jsonl) |
| Bluetooth controller over UART1 H4: HCI Reset and identification on the radio owner (optional service `OS_SERVICE_BLUETOOTH`) | board-qualified | 3.125 Mbaud default (`SUNSTONE_A733_BLUETOOTH_UART_BAUD`); Core 5.4 controller identified in 38 ms at 1.5 Mbaud and 60 ms at 3.125 Mbaud | [design](../designs/bluetooth-bringup.md), [records](../evidence/radio.jsonl) |
| BR/EDR inquiry and passive LE scan in the discovery fixture. Applications use `ss_ble_scan` for LE and `ss_classic_connect_discovered` for Classic discovery and connection | board-qualified | 16 LE advertisers in a 10.24 s scan | [design](../designs/bluetooth-bringup.md), [records](../evidence/radio.jsonl) |
| Bluetooth LE link as central and ATT client: one connection, GATT read, disconnection (the bring-up's calls; `include/sunstone_ble.h` replaces them) | board-qualified | connected in 67 ms; 16-byte value read and matched in about two 50 ms intervals | [design](../designs/bluetooth-bringup.md), [records](../evidence/radio.jsonl) |
| Bluetooth LE application interface, step 1: declared event ring, UUID-filtered unique scan, central link, GATT discovery, long read, write, notifications (`include/sunstone_ble.h`); no controller-to-host flow control (the controller refuses Host Buffer Size) | board-qualified | 300-byte read in 201 ms at a 50 ms interval; during a held ring 35 of 100 notifications dropped and counted, the link still served | [design](../designs/bluetooth-le-api.md), [records](../evidence/radio.jsonl) |
| Bluetooth LE peripheral with legacy advertising and a declared GATT server | board-qualified | One BlueZ central discovered five characteristics, read 300 bytes, wrote stored and deferred values and received a notification and a confirmed indication | [design](../designs/bluetooth-le-api.md#peripheral), [records](../evidence/radio.jsonl) |
| Bluetooth LE Secure Connections as central, bond reload and HID-over-GATT input | board-qualified with an emulated keyboard and mouse | One keyboard report and one mouse report on each of two encrypted links. The second link restored the key from a RAM-backed FAT32 file. | [Security and HID design](../designs/bluetooth-le-api.md#security), [records](../evidence/radio.jsonl) |
| Bluetooth LE Secure Connections as peripheral | board-qualified for Just Works | One central paired, read and wrote an encrypted characteristic. | [Security design](../designs/bluetooth-le-api.md#security), [records](../evidence/radio.jsonl) |
| Bluetooth LE receive processing and FIFO batching on core 0 | board-measured with an emulated GATT peer | At 3.125 Mbaud, 100 ordered notifications delivered 157,222 payload bytes per second without drops. The maximum time from H4 framing to application receipt was 23.792 µs. | [measurement design](../designs/bluetooth-uart-events.md#a-measurement-build-times-the-bluetooth-owner-on-core-0), [records](../evidence/radio.jsonl) |
| Bluetooth LE data length extension and 2M PHY | board-qualified with an emulated GATT peer | As central, the board held 13.75 ms with 251 link-layer octets and 2M both ways. Both ends verified 64 KiB at 135,213 receive and 131,877 transmit payload bytes per second. | [LE design](../designs/bluetooth-le-api.md#central), [records](../evidence/radio.jsonl) |
| Simultaneous LE central links | board-qualified with two distinct peers | Two ATT links overlapped for 324.785 ms with three paired operations and zero drops. The board requested 7.5 ms for both links. Both completed at 13.75 ms. The BlueZ peer later requested 30 to 50 ms and the controller applied 50 ms on that link. | [fixture](../designs/bluetooth-le-api.md#concurrent-link-fixture), [records](../evidence/radio.jsonl) |
| Bluetooth bonds on FAT32 | LE qualified across fresh runtime launches on port 3-3. Classic host-tested. | The LE restore read one 52-byte bond file from the SD data partition, restored encrypted HID and made zero card writes. The shared file format also stores Classic keys. | [LE design](../designs/bluetooth-le-api.md#the-application-stores-bonds-and-ccc-updates), [Classic design](../designs/bluetooth-classic-api.md), [records](../evidence/radio.jsonl) |
| Bluetooth Classic SSP and SPP | board-qualified with the BlueZ serial fixture | P-256 Just Works and encrypted RFCOMM received 512 KiB at 201,021 payload bytes per second with 1,012-byte frames, eight declared receive slots and the 3.125 Mbaud UART. | [design](../designs/bluetooth-classic-api.md), [records](../evidence/radio.jsonl) |
| Bluetooth AVRCP controller | board-qualified with an emulated player | Two accepted Play responses produced one Play call on the peer. | [design](../designs/bluetooth-classic-api.md#audio-and-media-controls), [records](../evidence/radio.jsonl) |
| Bluetooth Classic HID host | board-qualified with an emulated device | The app checked a 94-byte descriptor and received one keyboard report and one gamepad report over encrypted, device-initiated channels. | [design](../designs/bluetooth-classic-api.md#connecting-and-reading-input), [records](../evidence/radio.jsonl) |
| Bluetooth A2DP source | board-qualified with an emulated sink | The peer verified four 48 kHz joint stereo SBC frames totaling 332 compressed bytes over an encrypted stream. | [design](../designs/bluetooth-classic-api.md#audio-and-media-controls), [records](../evidence/radio.jsonl) |
| Bluetooth A2DP sink | board-qualified with an emulated source | After BlueZ pairing, the app verified four SBC frames totaling 332 compressed bytes over encrypted AVDTP. | [design](../designs/bluetooth-classic-api.md#audio-and-media-controls), [records](../evidence/radio.jsonl) |
| Bluetooth HFP gateway with CVSD capture | board-qualified with an emulated Hands-Free unit | The peer completed four AT exchanges. The board received 512 contiguous 8 kHz samples of a 500 Hz tone with zero packet loss in the capture window. | [design](../designs/bluetooth-classic-api.md#hands-free-audio-capture-over-the-radio-owner), [records](../evidence/radio.jsonl) |
| HFP voice-recognition activation and reconnection | Board with an emulated Hands-Free unit on 3-1 | Two 1,024-sample mSBC captures at 16 kHz, including one after activation with no loss. A separate CVSD run exercised reconnect. A physical headset remains untested. | [Design](../designs/bluetooth-voice-recognition.md) · [Records](../evidence/bluetooth-voice-recognition.jsonl) |
| TCP receive from a public HTTP source (stage limit 7) | board-tested | 90 MB at 253.2 Mbit/s with zero board receive drops | [HTTP control](#the-local-download-measures-loss-on-the-hosts-uplink) |
| TCP download from the local measurement host | board-tested, limited by loss on the host's uplink | 36.5 Mbit/s unpaced and about 16.4 Mbit/s during the socket pacing tests | [Local download](#the-local-download-measures-loss-on-the-hosts-uplink) |
| SDIO at 200 MHz SDR104 | board-qualified | sustained traffic after CMD19 tuning | [Platform](../radio-platform.md), [Data](../radio-data.md) |
| WPA3 SAE association and headset interoperability | open | | open work 5 and 6 |

Each LE scan command has a two-second deadline including time spent
waiting for a command credit. If disable cannot complete, the owner starts
controller recovery. This can interrupt other Bluetooth links. If teardown
retains the port, the service fails and leaves the hardware alone. The
[host model](../../checks/bt-restart.py) checks cancellation, credit loss,
a scan posted during failure and shutdown with a suspended caller.
With Wi-Fi idle on 3-3, a host dispatch fault injected after scan disable
caused one controller reopen. The first scan request through reopen took
1.110 s including the first scan. A second passive scan succeeded in
100.475 ms. [Record](../evidence/radio.jsonl) `1797920399230839474-6037ddf3`.
With command credit withheld by the host during scan enable, the owner
reported status 31 after 2.006 s. A fresh passive scan took 100.626 ms
without restarting the controller. Only the parameters went out for the
first request (11 bytes). The second sent all three commands (23 bytes).
The controller stayed responsive and the accept list stayed empty.
[Record](../evidence/radio.jsonl) `1797924684646958123-c75fbb9d`.
Loss of the HCI link and cancellation during Wi-Fi traffic remain open.
If the headset control channel breaks, the [HFP service](../../apps/os/bluetooth-classic-hfp.c)
discards queued voice packets during teardown. PCM already delivered to a
reader remains available. During continuous capture, loss of the audio
link ends the connection even if the control channel survives. The
[gateway](../bluetooth-hfp.md) retries after a timeout and waits for
the peer after a setup refusal. These cases have host coverage.

During a separate 600 s HFP check on 3-3 with an emulated peer, two 30 s
Wi-Fi uploads overlapped voice activations. The link stayed up. The owner
reported 14 loss markers, zero lost or dropped frames and a longest frame
gap of 142.6 ms. [Record](../evidence/one-os-image.jsonl)
`1797215213982103829-768eeafd`. This leaves real headset behavior open.

The [LE host model](../designs/bluetooth-le-api.md#requests-in-events-out)
checks that a worker sees an event arriving during wait registration.
In a separate case, the main task drains a final scan result before it
sees the controller failure. [TCP checks](../network-tcp.md) cover a client
ending its request while keeping the reply stream open, and cleanup
when the application releases a socket and the peer never closes.
After the final bytes, `ss_tcp_receive` reports orderly closure as
`SS_TCP_EOF` and failure as `-1`. These paths still need physical peers.

The [Classic host model](../../checks/bt-classic-owner.c) checks a peer
closing A2DP during a send and reopening a sink at a different sample rate.
The [AVRCP model](../../checks/bt-avrcp.c) checks a controller credit
arriving 101 ms after reply submission. The 100 ms reply deadline applies
until L2CAP accepts the packet. Verify both cases with a physical peer.

The [radio owner check](../../checks/board-radio.c) covers a pending TCP
accept when Wi-Fi drops. The owner returns an empty result before a later
close can retire the listener. A fresh SSH command after external link loss
still needs a controlled access point.

## Provisioning and status

A provisioned card can join on boot for SSH. If the station has no saved
network it waits for one. USB setup can save a WPA2 network and a login key
while the board is offline. The SSH commands `wifi` and `net` report
association and address state separately. `wifi` also reports retry and
authentication counts, the channel and the link rate with its measurement
context. The last disconnect reason comes from the firmware indication.
It remains visible across a new association. A beacon loss clears the
reason because the firmware supplies no code.
[Board setup](../designs/board-setup.md) · [Status formatter](../../apps/os/wifi-status.c)

USB and SSH share the [profile update](../../apps/os/wifi-settings.c).
A settings change holds the settings lock from the card operation through
the radio reply. The [host check](../../checks/console-setup.c) covers a
delayed reply and a saved profile that the radio could not apply. Other
settings writers can wait while the radio starts.

The owner publishes association and address changes together. USB `net`
also reports whether SSH has a listener or encountered a startup error.
A bound listener can outlive the current network lease. Check the address
before trying to connect. When DHCP renews the same address with a
different subnet or router, [new connections](../../checks/net-task.c)
use the current lwIP interface settings. The host check keeps the existing
connection open and observes ARP for the new gateway.

When an address expires or changes, the stack drops incomplete IPv4
datagrams, pending ARP packets and queued control frames. This keeps
fragments from different leases separate even if the new lease reuses
the address. The stack then retries UDP sends waiting for
address resolution. Frames already handed to the radio are outside this
queue. The host check verifies that a delayed ARP reply cannot release
an old echo and that the listener accepts a fresh connection after DHCP
succeeds. A live reconnect still needs a fresh SSH command at the new lease.

After a connection refusal or failed handshake, the radio delays retries
for that profile and scans for other saved networks. If all profiles are
waiting, it sleeps until the earliest retry. The [host check](../../checks/board-radio-status.c)
covers two visible networks with independent retry delays. A fresh SSH
command through the alternative network still needs a board test.

If the link drops again after authorization but before the network resumes,
the owner keeps the interface offline, retires the keys and scans again
after the link retry delay. In the [host model](../../checks/board-radio.c),
the first scan missed the access point. A later scan found it on channel 6
after a move from channel 1. The owner recovered even after a second loss
between authorization and network startup.

After each successful reconnection the owner waits for a lease before
refreshing the [next boot’s channel and address](../wifi-credentials.md#what-the-board-remembers-of-its-last-join).
A change in the observed channel set, address or profile can queue one
140-byte replacement. The [host check](../../checks/board-radio-status.c)
covers channel and address changes and a refused storage request.
The owner updates its copy in memory before submitting the request.
If storage refuses it, an identical join skips the write and the card
can retain an older value.

If DHCP cannot allocate its client after reassociation, the network task
[retries discovery](../network-task.md) until the client starts. In the
[host model](../../checks/net-task.c), two allocation failures delayed
the next attempts by 125 and 250 ms. The existing listener accepted a
new connection after the lease arrived. External access-point loss and
return under load still need a board test.

[Classic discovery](../designs/bluetooth-classic-api.md) reports named
peers and paging data. The existing automatic connection API remains
available. Host fixtures cover multiple responders, cancellation at the
end of a search and selection of a different headset. Test search,
pairing and voice capture with a physical headset before deployment.

## The local download measures loss on the host's uplink

The Linux measurement host's uplink limits the LAN download through the access
point. During the unpaced transfer, the host delivered 36.5 Mbit/s and
retransmitted 354 TCP segments. A host counter snapshot found 1.57% of bytes
retransmitted on live Internet TCP connections and 554,763 TCP segment
retransmissions among about 37.6 million segments since boot. The wireless
counters recorded 181 frames that failed after link-layer retries. The
similar retransmission fractions across destinations and earlier frame
traces point to loss on the host's outbound path through the access point.
[Radio data](../radio-data.md) · [Host counter evidence](../evidence/radio.jsonl)

The pacing tests used the same board image and peer workload. The median
sampled TCP pacing rate was about 22 Mbit/s at both caps. About 1.6% of the
sender's data segments were retransmitted in each run. The sender spent
zero time limited by the receive window or its send buffer.

| Socket cap (Mbit/s) | Delivered (Mbit/s) | Median and maximum sampled TCP pacing (Mbit/s) | Sender retransmissions / data segments |
| --- | --- | --- | --- |
| 240 | 16.44 | 22.1 / 127.3 | 149 / 9,070 |
| 320 | 16.25 | 21.7 / 93.5 | 143 / 8,794 |

With a 1,448-byte TCP payload, a 6.4 ms round trip and 1.6% as an estimate
of loss probability, the Mathis et al. Reno model gives
`(1,448 B × 8 bits/B / 0.0064 s) × 1.22 / √0.016 ≈ 17.5 Mbit/s`.
That is close to the paced 16.4 Mbit/s. The unpaced run used CUBIC, which can
grow its congestion window faster than Reno.
[Mathis et al.](https://doi.org/10.1145/263932.264023) · [CUBIC specification](https://www.rfc-editor.org/rfc/rfc9438.html)

The public HTTP control bypassed the measurement host's uplink. The board
received 90 MB in 2.843 s, or 253.2 Mbit/s, with zero receive drops. It used
the same SunstoneOS TCP receive code and SDIO transport as the LAN tests.
[HTTP board run 1796974807383920394-e66335a3](../evidence/radio.jsonl)

## Owner cost and PHY mode

The radio owner services Bluetooth when an IRQ, work publication or deadline calls for
it. The Wi-Fi owner checks account for about 1.5 µs of a 45 µs profiled pass.
With the Bluetooth controller started and idle, a 90 MB download occupied 39.5% of the phase on the
core-5 owner after the scheduling change. These measurements leave CPU time
available at full download speed. [Radio evidence](../evidence/radio.jsonl)

VHT is the default, with station power save off. HE remains a selectable mode
for measurements. Its throughput and stalls depend on the access point and
firmware. [PHY measurements](../radio-wifi.md#the-station-associates-with-vht-not-he-by-default)

## Open work

1. Qualify card-interrupt delivery after an empty SDIO status read on the board. The transport acknowledges the controller latch before reading the function status and rechecks a fresh latch or a soft interrupt with no reported data. The focused host check is `checks/event-misc-sdio.py --transport-only`.
2. Qualify territory-enabled wildcard probes with an RF capture. Check that the firmware keeps listen-only channels passive, and measure transmit power with the fitted antenna before relying on the country table for regulatory compliance. Qualify the current remembered-channel scan across several access points and a channel move. The 2.97 s boot record used the single-channel implementation.
3. Exercise recovery after an external link loss and a channel move, including scan fallback, a fresh lease and socket recovery. The deliberate disconnect fixture exercised reassociation to the same network. [Recovery design](../designs/radio-service-stages.md#link-loss-and-reassociation)
4. Qualify 1.8 V signalling on an SDIO card that requires CMD11. The board module reaches SDR104 at the approved signalling voltage. [Clock and tuning sequence](../radio-platform.md)
5. Complete WPA3 SAE: the arithmetic exists, while external authentication, protected management frames and SAE association remain.
6. Qualify the physical entropy source, key-state observations, sustained receive deadlines, broader RF modes, coexistence, fault recovery and headset interoperability.
7. Qualify physical LE keyboards and mice.
8. Establish 7.5 ms LE operation. The AIC reported 13.75 ms for exact 7.5 ms requests in both roles. Both stream fixtures require the applied interval before measuring.

## Evidence

Design: [headset voice recognition](../designs/bluetooth-voice-recognition.md) (`docs/evidence/bluetooth-voice-recognition.jsonl`).

Board results are records in `docs/evidence/radio.jsonl`; add one with `tools/evidence.py add`.
