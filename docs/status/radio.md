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

<!-- evidence-table:begin -->
145 records in `docs/evidence/radio.jsonl`; run `tools/evidence.py sync` to regenerate this table.

| Entry or record | Date | Port | Image | Outcome | Verdict | Measurements |
| --- | --- | --- | --- | --- | --- | --- |
| `1793739986203659373-932efd85` | 2026-11-03 | 3-1 | `8733236de272` | returned | passed | run_total 20.022 s, guard_asked 1, guard_observed 1, guard_refused 0, gpio_pow_val 3.46013e+07 raw, sgpio_pow_val 14 raw, platform_stage 34 raw, bldo5_enable_byte 188 raw, bldo5_selector 13 raw, bldo5_programmed 1.8e+06 uV, dcdc1_programmed 3.3e+06 uV, cldo1_programmed 1.8e+06 uV, function_count 2, cccr_revision 3, sdio_revision 4, sdio_ocr_offered 2.70113e+09 raw, sdio_ocr_selected 3.14573e+06 raw, rca 14603 raw, function0_manufacturer 51361 id, function0_device 130 id, function1_manufacturer 51361 id, function1_device 130 id, function1_class 7 class, function2_manufacturer 51361 id, function2_device 386 id, function2_class 7 class, shutdown_readbacks_matched 1 |
| `1793750775070389039-2a278fd8` | 2026-11-04 | 3-1 | `d095536d632b` | returned | passed | run_total 20.144 s, bldo5_needs_power_on 1, bldo5_already_on 0, bldo5_enable_byte 188 raw, bldo5_selector 13 raw, bldo5_programmed 1.8e+06 uV, dcdc1_programmed 3.3e+06 uV, cldo1_programmed 1.8e+06 uV, gpio_pow_val 3.46013e+07 raw, sgpio_pow_val 14 raw, shutdown_readbacks_matched 1, chip_word 4.21157e+09 raw, subrevision_word 2081 raw, chip_revision 7 raw |
| `1793751829256885762-dd962cad` | 2026-11-04 | 3-1 | `ff081d22b824` | returned | passed | run_total 23.57 s, card_wide 1, firmware_state_start_confirmed 1, firmware_error 0, firmware_phase_start 6 phase, last_confirmation_ms_mod_65536 16749 ms, table_pairs_done 2880 pairs, image_bytes_sent_last 0 bytes, shutdown_readbacks_matched 1, chip_word 4.21157e+09 raw, subrevision_word 2081 raw |
| `1793752769560538673-7b89ebe1` | 2026-11-04 | 3-1 | `66f9a0bd3763` | returned | passed | run_total 24.974 s, aps_listed 22, aps_reported 31, aps_dropped 0, aps_2_4ghz 22, aps_5ghz 0, last_confirmation_ms_mod_65536 16370 ms, table_pairs_done 2880 pairs, shutdown_readbacks_matched 1, record_bytes 1200 bytes |
| `1793761734761083932-a96b3c78` | 2026-11-04 | 3-1 | `dcd4930f6aa0` | returned | passed | run_total 19.784 s, bytes_returned 32 bytes, task_us 4001 us, task_status 0 raw, task_error 0 raw, ce_reg_lpc 2 raw, step_limit_us 2e+06 us, ce_clk_reg 2.16426e+09 raw, ce_bgr_reg 196611 raw, mbus_word 4 raw |
| `1793925365211028755-3af212b9` | 2026-11-06 | 3-1 | `6cbe14831d82` | returned | passed | run_total 25.941 s, aps_listed 13, aps_reported 14, aps_dropped 0, aps_2_4ghz 13, aps_5ghz 0, last_confirmation_ms_mod_65536 17048 ms, table_pairs_done 2880 pairs, shutdown_readbacks_matched 1 |
| `1793949162186791205-7bddae46` | 2026-11-06 | 3-1 | `d2db61db27dd` | returned | passed | run_total 29.606 s, run_total 29.61 s, aps_listed 15, aps_reported 16, aps_dropped 0, aps_2_4ghz 15, aps_5ghz 0, last_confirmation_ms_mod_65536 17887 ms, table_pairs_done 2880 pairs, shutdown_readbacks_matched 1 |
| `1794738427185556712-c450b701` | 2026-11-15 | 3-1 | `cc769b60e80e` | returned | failed | run_total 30.734 s, connect_after_arming 4.131 s, fault_after_arming 5.586 s, return_after_arming 5.683 s, eapol_received 2, eapol_sent 2, rsn_state 9 raw, expected_cfm 37 id, cfm_bytes 0 bytes, command_bound 1000 ms |
| `1794745255109339882-f869332f` | 2026-11-15 | 3-1 | `3e837321a798` | returned | failed | run_total 29.555 s, connect_after_arming 4.124 s, fault_after_arming 4.545 s, return_after_arming 4.643 s, eapol_received 2, eapol_sent 2, rsn_state 9 raw, expected_cfm 37 id, cfm_bytes 2 bytes, cfm_status 0 raw, trace_rx_last_id 37 id, command_bound 6000 ms |
| `1794751437798567373-be2dcf1b` | 2026-11-15 | 3-1 | `204b58a7782b` | returned | passed | run_total 30.023 s, connect_after_arming 4.13 s, authorized_after_arming 4.554 s, return_after_arming 4.663 s, eapol_received 2, eapol_sent 2, rsn_state 9 raw, aps_listed 7, aps_2_4ghz 7, aps_5ghz 0, table_pairs_done 2880 pairs, slowest_confirmed_id 36 id, slowest_confirmation 0 ms, trace_last_command 5124 id, trace_last_response 5125 id, orderly_shutdown_matched 1 |
| `1794762013628333724-64b494b3` | 2026-11-15 | 3-1 | `12e2cfab18e7` | returned | failed | run_total 35.946 s, connect_after_arming 4.119 s, fault_after_arming 10.48 s, return_after_arming 10.583 s, eapol_received 2, eapol_sent 2, rsn_state 9 raw, aps_listed 9, table_pairs_done 2880 pairs, key_add_wait 5999 ms, status_reads_after_write 1, last_status 0 raw, rx_records_after_write 0, radio_interrupts_after_write 0, host_saw_sdio_latch 0, failure_shutdown_matched 1 |
| `1796716914027862158-52097eff` | 2026-12-08 | 3-1 | `4fe624ccb881` | returned | failed | run_total 45.735 s, launch 25.944 s, eapol_received 2, eapol_sent 2, rsn_state 9 raw, slowest_confirmed_id 36 id, slowest_confirmation 0 ms, dhcp_discover_sent 1, dhcp_discover_first 249 ms, dhcp_offer_first 3621 ms, dhcp_ack_first 3661 ms, dhcp_naks 0, lease 86400 s, dns_servers 1, dns_queries 0, dns_responses 0, ip_task_wakes 844, ip_task_empty_wakes 778, orderly_shutdown_matched 1 |
| `1796718133588131154-15a019fc` | 2026-12-08 | 3-1 | `ae869cf71838` | returned | passed | run_total 34.909 s, eapol_received 2, eapol_sent 2, slowest_confirmation 0 ms, dhcp_discover_sent 1, dhcp_discover_first 250 ms, dhcp_offer_first 262 ms, dhcp_ack_first 274 ms, dhcp_naks 0, lease 86400 s, dns_servers 1, dns_lookups 2, dns_retries 1, tx_dropped 0, dns_queries 1, dns_responses 1, dns_query_first 5274 ms, dns_response_first 5312 ms, dns_answers 2, ip_task_wakes 921, ip_task_empty_wakes 867, transport_interrupts 0 |
| `1796718877831321940-0dfae5ac` | 2026-12-08 | 3-1 | `4d2e6e58e731` | returned | passed | run_total 29.888 s, eapol_received 2, eapol_sent 2, slowest_confirmation 0 ms, dhcp_discover_sent 1, dhcp_discover_first 249 ms, dhcp_offer_first 258 ms, dhcp_ack_first 304 ms, dhcp_naks 0, lease 86400 s, dns_servers 1, dns_lookups 1, dns_retries 0, tx_dropped 0, dns_queries 1, dns_responses 1, dns_query_first 321 ms, dns_response_first 352 ms, dns_answers 2, ip_task_wakes 105, ip_task_empty_wakes 89, transport_interrupts 0 |
| `1796731300878617160-ef881447` | 2026-12-08 | 3-1 | `b932f91f93a2` | returned | passed | run_total 38.329 s, connect 18.982 ms, first_byte 71.149 ms, body_time 8324.3 ms, throughput 1007.7 kbit/s, body_bytes 1.04858e+06, header_bytes 1318, receives 750, http_status 200, dns_lookups 1, dns_retries 0, dns_time 53 ms, dhcp_ack_first 268 ms, ip_task_wakes 924 |
| `1796745933851556180-f7f17145` | 2026-12-08 | 3-1 | `79acc33e295e` | returned | failed | run_total 30.906 s |
| `1796746342351083725-88a52d19` | 2026-12-08 | 3-1 | `d294b48cda8e` | returned | failed | run_total 30.668 s |
| `1796747141052374431-c4c9e84d` | 2026-12-08 | 3-1 | `20ab705efeed` | returned | failed | run_total 25.347 s |
| `1796747268403234937-2074617f` | 2026-12-08 | 3-1 | `17611547593e` | returned | failed | run_total 34.524 s |
| `1796847385247123140-45917259` | 2026-12-09 | 3-1 | `1d92f68f3d8b` | returned | passed | run_total 40.647 s, download_body 4.1943e+06 [B], download_rate 43.414 [Mbit/s], download_owner_time 514.171 [ms], download_owner_passes 8352 |
| `1796859109526203886-0eb940be` | 2026-12-09 | 3-1 | `4288008ecae1` | returned | passed | run_total 41.712 s, download_owner_time 1036.53 [ms], download_owner_passes 16482 |
| `1796859310471302682-8f8cb0ea` | 2026-12-09 | 3-1 | `cb4c9bce7ba6` | returned | passed | run_total 45.07 s, download_owner_time 782.378 [ms], download_owner_passes 12350 |
| `1796859995127923111-215ec3fd` | 2026-12-09 | 3-1 | `cb61318f5ef1` | returned | passed | run_total 47.405 s, download_owner_time 497.913 [ms], download_owner_passes 7575 |
| `1796860214352875461-88d20e13` | 2026-12-09 | 3-1 | `39c13249f0b5` | returned | passed | run_total 42.544 s, download_owner_time 592.787 [ms], download_owner_passes 8878 |
| `1796886247402774358-bb878b7e` | 2026-12-09 | 3-1 | `8a411e916794` | returned | passed | run_total 37.322 s, body_bytes 9e+07 B, throughput 117.7 Mbit/s, tcp_duplicate_segments 4, reorder_copies_dropped 0 |
| `1796863895209127934-a3eb31cb` | 2026-12-10 | 3-1 | `e7a1da473dc8` | returned | passed | run_total 40.385 s, download_body 4.1943e+06 [B], download_rate 19.87 [Mbit/s], download_owner_time 177.332 [ms], download_owner_passes 2303 |
| `1796884579924709197-82e3e1c6` | 2026-12-10 | 3-1 | `3b5eb5414857` | returned | passed | run_total 57.073 s, download_body 3.02632e+07 [B], download_rate 38.782 [Mbit/s], download_owner_time 873.834 [ms], download_owner_passes 12280 |
| `1796887201065721763-ba412037` | 2026-12-10 | 3-1 | `e315a089986d` | returned | passed | run_total 44.84 s, download_owner_time 2150.07 [ms], download_owner_passes 32976 |
| `1796887249468929017-7b9c28ea` | 2026-12-10 | 3-1 | `debb90e1d235` | returned | passed | run_total 45.026 s, download_owner_time 1269.91 [ms], download_owner_passes 16946 |
| `1796887540365811809-9d44e1ac` | 2026-12-10 | 3-1 | `199d003daf04` | returned | passed | run_total 34.971 s, download_body 9e+07 [B], download_rate 250.299 [Mbit/s], download_owner_time 1187.02 [ms], download_owner_passes 10117 |
| `1796888342565645055-e2517f77` | 2026-12-10 | 3-1 | `f744a7ca809b` | returned | passed | run_total 57.252 s, throughput 201 Mbit/s, segments 106973, retransmitted_segments 0 |
| `1796888420742712023-77810dca` | 2026-12-10 | 3-1 | `f744a7ca809b` | returned | passed | run_total 35.262 s, download_body 9e+07 [B], download_rate 256.585 [Mbit/s], download_owner_time 1162.62 [ms], download_owner_passes 12910 |
| `1796889884602105660-0be27cca` | 2026-12-10 | 3-1 | `9c0fe39ed981` | returned | passed | run_total 20.06 s, hci_version 13, lmp_version 13, manufacturer 2875 raw, acl_mtu 1021 bytes, acl_packets 9, sco_mtu 255 bytes, sco_packets 4, le_supported 1, address_present 1, open_to_ready_us 38318 us, firmware_seen_us 1.15389e+07 us, unsolicited 0, pm2_function 15 raw, normal_return 1 |
| `1796890370817918806-f8e67c4c` | 2026-12-10 | 3-1 | `fa72163e9fc2` | returned | passed | run_total 41.09 s, inquiry_reports 0, inquiry_distinct 0, le_reports 61, le_distinct 16, le_rssi_below_minus80 2, le_rssi_minus80_to_minus71 9, le_rssi_minus70_to_minus51 3, le_rssi_minus50_to_minus31 2, overflow 0, launch_s 25.48 s, normal_return 1 |
| `1796899519993420512-320df89d` | 2026-12-10 | 3-1 | `f744a7ca809b` | returned | passed | run_total 56.894 s, throughput 20 Mbit/s |
| `1796900731975304885-d143524d` | 2026-12-10 | 3-1 | `7516671badcf` | returned | passed | run_total 34.534 s, download_body 9e+07 [B], download_rate 242.82 [Mbit/s], download_owner_time 1119.81 [ms], download_owner_passes 21754 |
| `1796904924722117037-595a496e` | 2026-12-10 | 3-3 | `21111039a787` | returned | passed | run_total 31.175 s, launch_s 15.77 s, connect_ms 67.1 ms, find_ms 119.9 ms, read_ms 100.3 ms, close_ms 48.6 ms, interval_ms 50 ms, latency 0, supervision_ms 3000 ms, value_match 1, disconnect_reason 22, frames_in 4, frames_out 4, frames_dropped 0, att_served 2, target_reports 10, le_reports 108, le_distinct 20, le_adv_ind 92, le_adv_nonconn_ind 16, le_multi_type_responders 0, normal_return 1 |
| `1796905477842725053-3c76e330` | 2026-12-10 | 3-1 | `dec67ee30508` | returned | passed | run_total 34.969 s, throughput 240 Mbit/s, bytes_received 9e+07 B, segments 62201, segments_after_gap 24 |
| `1796908719435676428-18f6babb` | 2026-12-10 | 3-1 | `ba6db6ef3a44` | returned | passed | run_total 56.579 s, reordered_wifi_frames 0, receive_window 2 MiB, median_congestion_window 7 segments, max_congestion_window 43 segments |
| `1796908939602041380-0c0ea090` | 2026-12-10 | 3-1 | `ba6db6ef3a44` | returned | passed | run_total 59.027 s, segment_loss 1.5 %, throughput 17 Mbit/s |
| `1796909264985528854-cb41312c` | 2026-12-10 | 3-1 | `e0e337060011` | returned | passed | run_total 42.205 s, low_offer_rate 20 Mbit/s, low_offer_datagrams 2500, low_offer_loss 0 %, high_offer_rate 100 Mbit/s, high_offer_loss 5.2 %, datagram_bytes 1500 B |
| `1796918557860911347-7d253014` | 2026-12-10 | 3-1 | `e5e6a586dba3` | returned | failed | run_total 20.693 s, host_buffer_size_a_status 17, host_buffer_size_b_status 17, host_buffer_size_c_status 17, normal_return 1 |
| `1796919001405714410-6eddf6f0` | 2026-12-10 | 3-1 | `730f9b1aa28f` | returned | passed | run_total 22.878 s, connect_ms 217.7 ms, discover_ms 548.9 ms, read_ms 200.8 ms, write_ms 99.2 ms, subscribe_ms 100 ms, notify_ms 1307.5 ms, close_ms 49.2 ms, interval_ms 50 ms, att_mtu 247, characteristics 3, descriptors 1, read_length 300, read_match 1, notifications_received 65, notifications_dropped 35, dropped_reported 35, notifications_in_order 65, content_ok 65, events_max 64, frames_dropped 0, frames_in 80, frames_out 15, disconnect_reason 22, peer_writes_matching 1, normal_return 1 |
| `1796933763101959819-cbfcfdbf` | 2026-12-10 | 3-1 | `c41ffe44b2aa` | returned | failed | run_total 20.997 s, bluetooth_ready 1.16835e+07 us, advertising_start 36 us, connections 0 |
| `1796933909321172563-ef1228c2` | 2026-12-10 | 3-1 | `ddf86e29300e` | returned | passed | run_total 26.989 s, bluetooth_ready 1.16253e+07 us, advertising_start 19012 us, connection 338431 us, application_exchange 4.69654e+06 us, host_exchange 2221.23 ms, characteristics 5, read 300 bytes, matching_writes 2, notification 16 bytes, indication 16 bytes, att_responses 21, frame_drops 0 |
| `1796938710179093978-5cd5a30a` | 2026-12-10 | 3-1 | `0ebfa9dd12ce` | returned | failed | run_total 39.628 s, launch 21.0237 s, board_udp_sent 2048 bytes, board_udp_validated 0 bytes, post_tx_sdio_reads_512 34 reads, post_tx_sdio_reads_1024 1 reads, post_tx_sdio_largest_read 1024 bytes, post_tx_sdio_largest_read_delay 5.02534 s, normal_rom_return 1 |
| `1796942129429942993-86b898b0` | 2026-12-10 | 3-1 | `2b6ced482c5f` | returned | passed | run_total 30.155 s, board_to_peer 2048 bytes, peer_to_board 2048 bytes, peer_route_mtu 1500 bytes, board_exchange 48.324 ms, peer_ack 7.211 ms, sdio_receive 2560 bytes |
| `1796943677383116620-1f49b499` | 2026-12-10 | 3-3 | `f4d0d8b1b70e` | returned | failed | run_total 23.604 s, central_links 1, first_link 1.37568e+06 us, smp_error 8, keyboard_reports 0, mouse_reports 0 |
| `1796944009533518998-9a421631` | 2026-12-10 | 3-3 | `ab65bd0f8403` | returned | failed | run_total 60.277 s, first_link 3.06518e+06 us, restored_link 2.34997e+06 us, bonds_saved 1, bonds_restored 1, keyboard_reports 2, mouse_reports 2, peripheral_links 0 |
| `1796944171947072133-03bafe1c` | 2026-12-10 | 3-3 | `ab65bd0f8403` | returned | failed | run_total 60.875 s, first_link 3.86216e+06 us, restored_link 2.59998e+06 us, bonds_saved 1, bonds_restored 1, keyboard_reports 2, mouse_reports 2, peripheral_links 0 |
| `1796944506265424915-fd9f5b90` | 2026-12-10 | 3-3 | `ab65bd0f8403` | returned | passed | run_total 31.876 s, first_link 3.06133e+06 us, restored_link 2.34998e+06 us, peripheral_link 4.73518e+06 us, application_elapsed 1.06691e+07 us, fresh_bonds 2, bonds_restored 1, keyboard_reports 2, mouse_reports 2, peripheral_links 1, protected_reads 1, protected_writes 1 |
| `1796951936455356517-f5c463a0` | 2026-12-11 | 3-1 | `d3773144e2f7` | returned | failed | run_total 23.641 s, application_connected_interval 13.75 ms, parameter_updates 1, notification_count 100, received_payload 20000 B, notification_span 377.537 ms, payload_rate 52445 B/s, uart_interrupts 609, fifo_mean 22.598 us, fifo_max 41.083 us, fifo_interrupted 11, hci_event_mean 0.221 us, owner_event_mean 0.615 us, hci_acl_mean 0.111 us, owner_acl_mean 0.971 us, frame_to_notification_mean 12.416 us, frame_to_notification_max 14.292 us, frame_to_scan_report 14.333 us, notification_overflow 0 |
| `1796952524268112456-f851577c` | 2026-12-11 | 3-1 | `e9c755c87482` | watchdog-reset | failed | run_total 43.138 s, peer_channels 0 |
| `1796953098491904231-ef6a3cc8` | 2026-12-11 | 3-1 | `fd0e09b52401` | watchdog-reset | failed | run_total 38.131 s, peer_channels 0, bluetooth_fault 0 x4300042c |
| `1796953843192016973-0aa84382` | 2026-12-11 | 3-1 | `f84fa23041a8` | returned | failed | run_total 37.043 s, peer_channels 0, hci_status 0 x05, application_us 1.18177e+07 us |
| `1796967804437487012-3c5ce9a9` | 2026-12-11 | 3-3 | `8b3dede6c5e1` | returned | passed | run_total 24.784 s, application_us 3.7474e+06 µs, link_us 2.5841e+06 µs, fresh_bonds 1, keyboard_reports 1, mouse_reports 1, bond_file_bytes 52 B, sd_data_written 512 B, sd_metadata_written 4096 B, interval_us 50000 µs |
| `1796967858319896069-d6161329` | 2026-12-11 | 3-3 | `8b3dede6c5e1` | returned | passed | run_total 24.122 s, application_us 3.03873e+06 µs, link_us 1.88156e+06 µs, file_imports 1, restored_encryption 1, fresh_bonds 0, keyboard_reports 1, mouse_reports 1, bond_file_bytes 52 B, sd_data_written 0 B, sd_metadata_written 0 B, interval_us 50000 µs |
| `1796968027500978704-a8394b0e` | 2026-12-11 | 3-3 | `814c83820f05` | watchdog-reset | failed | run_total 61.615 s, peer_channels 0, pairing_callbacks 0, last_hci_opcode 1041 |
| `1796968396435671818-3abd5499` | 2026-12-11 | 3-1 | `deef45fe2013` | returned | passed | run_total 53.721 s, connections 1, writes_matched 1, connect_us 3.06327e+07 µs, exchange_us 2.16993e+06 µs |
| `1796968454053360967-832cdd7f` | 2026-12-11 | 3-1 | `c8849ccbe491` | returned | passed | run_total 58.404 s, lan_upload_reference 145.321 [Mbit/s], lan_upload_current 159.828 [Mbit/s], lan_download 35.885 [Mbit/s], tx_mcs 9, owner_up_reference 10.9 [%], owner_up_current 12 [%], owner_down 7.6 [%] |
| `1796968521972344817-dd7470ae` | 2026-12-11 | 3-3 | `36cec34abb3d` | returned | passed | run_total 28.05 s, peak_links 2, overlapping_rounds 3, overlap_us 324785 µs, bluez_read_matched 300 B, native_read_matched 300 B, dropped_frames 0, le_acl_packet_bytes 251 B, le_acl_credits 14, requested_initial_interval 7.5 ms, bluez_initial_interval 13.75 ms, board_initial_interval 13.75 ms, bluez_requested_minimum 30 ms, bluez_requested_maximum 50 ms, bluez_final_interval 50 ms |
| `1796968594429329222-3985d93d` | 2026-12-11 | 3-3 | `577c0c8b4d4f` | watchdog-reset | failed | run_total 39.507 s, peer_channels 0, pairing_callbacks 0, profile_open_failures 1, last_hci_opcode 5128 |
| `1796968675168224756-c18c7d8f` | 2026-12-11 | 3-1 | `c8849ccbe491` | returned | passed | run_total 35.787 s, http_body 9e+07 [B], http_body_time 2955.39 [ms], http_rate 243.622 [Mbit/s], owner_running 1150.97 [ms], owner_share 37.7 [%], owner_passes 24848, owner_running_per_pass 46.32 [µs], wifi_pass 45 [µs], owner_check_time 37005 [µs], owner_checks 190805, host_register_time 114025 [µs], transport_observe_time 42921 [µs], receive_dma_clean_time 14101 [µs], receive_dma_invalidate_time 11366 [µs] |
| `1796968941583177794-8732322f` | 2026-12-11 | 3-3 | `577c0c8b4d4f` | returned | failed | run_total 36.762 s, application_us 1.24476e+07 µs, local_io 3, remote_io 3, local_auth_requirements 4, remote_auth_requirements 4, positive_confirmation_acknowledged 1, ssp_status 5, auth_status 5, peer_channels 0 |
| `1796969111159537480-c1d39a50` | 2026-12-11 | 3-1 | `577c0c8b4d4f` | returned | failed | run_total 35.571 s, application_us 1.12359e+07 µs, pairing_steps 0, profile_channels 0 |
| `1796969149441013137-9ea8cf4d` | 2026-12-11 | 3-1 | `c8849ccbe491` | returned | passed | run_total 36.038 s, http_body 9e+07 [B], http_body_time 3786.33 [ms], http_rate 190.158 [Mbit/s], owner_running 1164.52 [ms], owner_share 30.3 [%], owner_passes 23493, owner_running_per_pass 49.57 [µs] |
| `1796969281083026855-2abd6d70` | 2026-12-11 | 3-1 | `212053730892` | returned | passed | run_total 42.531 s, http_body 9e+07 [B], http_body_time 2796.09 [ms], http_rate 257.503 [Mbit/s], owner_running 1128.43 [ms], owner_share 39.5 [%], owner_passes 25721, owner_running_per_pass 43.87 [µs], table_write_time 506.959 [ms], wifi_pass 42.34 [µs] |
| `1796969332005221297-1a385a6a` | 2026-12-11 | 3-1 | `577c0c8b4d4f` | returned | failed | run_total 39.321 s, application_us 1.12851e+07 µs, pairing_steps 0, profile_channels 0 |
| `1796969373312610234-28649f90` | 2026-12-11 | 3-1 | `e9f765fb648d` | returned | passed | run_total 39.365 s, http_body 9e+07 [B], http_body_time 2851.23 [ms], http_rate 252.523 [Mbit/s], owner_running 1118.91 [ms], owner_share 38.6 [%], owner_passes 25382, owner_running_per_pass 44.08 [µs], table_write_time 23.617 [ms], table_readback_time 601.949 [ms], table_words_verified 2763 |
| `1796969400363628146-487a6781` | 2026-12-11 | 3-1 | `212053730892` | returned | passed | run_total 38.713 s, http_body 9e+07 [B], http_body_time 2825.88 [ms], http_rate 254.787 [Mbit/s], owner_running 1133.62 [ms], owner_share 39.2 [%], owner_passes 25784, owner_running_per_pass 43.97 [µs] |
| `1796969505913682513-f9a07fda` | 2026-12-11 | 3-3 | `deef45fe2013` | returned | inconclusive | run_total 32.123 s, att_requests 12, board_connections 1, prior_aggregate_bond_present 1, gatt_identity_operations_verified 0 |
| `1796969511746730357-58e30eed` | 2026-12-11 | 3-1 | `212053730892` | returned | passed | run_total 59.084 s, lan_upload_reference 180.347 [Mbit/s], lan_upload_current 133.091 [Mbit/s], lan_download 36.479 [Mbit/s], tx_mcs 9, owner_up_reference 14.1 [%], owner_up_current 10.4 [%], owner_down 7.8 [%] |
| `1796969580876597935-7a461226` | 2026-12-11 | 3-1 | `cdf28bdb6331` | returned | passed | run_total 57.796 s, lan_upload_reference 164.436 [Mbit/s], lan_upload_current 114.076 [Mbit/s], lan_download 45.286 [Mbit/s], tx_mcs 11, owner_up_reference 13.4 [%], owner_up_current 8.9 [%], owner_down 7.5 [%] |
| `1796969692625306460-5b0bc974` | 2026-12-11 | 3-1 | `25a9a7fa10e7` | returned | failed | run_total 42.672 s, application_us 1.2179e+07 µs, encrypted_links 0, sbc_bytes 0 |
| `1796969809192798359-73a6fdfe` | 2026-12-11 | 3-1 | `06d992db3186` | returned | passed | run_total 26.574 s, notification_count 100, notification_overflow 0, received_payload 20000 B, notification_span 281775 µs, payload_rate 70978.7 B/s, uart_interrupts 300, uart_rx_bytes 22601 B, uart_tx_bytes 654 B, fifo_calls 319, fifo_uninterrupted_total 12930.7 µs, hci_event_mean 0.201 µs, hci_acl_mean 0.1 µs, owner_event_mean 0.592 µs, owner_acl_mean 0.945 µs, frame_to_notification_mean 12.3 µs, frame_to_notification_max 12.917 µs |
| `1796969902928023341-bc1bc311` | 2026-12-11 | 3-1 | `53b7f389cefb` | returned | failed | run_total 57.971 s, application_us 3.10822e+07 µs, hci_disconnect_status 8, encrypted_links 0, synchronous_packets 0 |
| `1796970082959141091-c1241908` | 2026-12-11 | 3-3 | `06d992db3186` | returned | passed | run_total 23.927 s, challenge_write_matched 1, gatt_read_bytes 300 B, notifications 100, initial_prior_bond 0, bonds_removed 0 |
| `1796970147677020585-369ec652` | 2026-12-11 | 3-3 | `577c0c8b4d4f` | returned | passed | run_total 38.643 s, application_us 1.41698e+07 µs, bonds 1, encrypted_links 1, link_key_type 7, encryption_mode 2, serial_in 32768 B, serial_out 8 B, serial_first_to_last 726319 µs, serial_rate 44938.9 B/s, uart_interrupts 1318, hci_acl_count 257, hci_event_count 255, hci_acl_mean 0.118 µs, hci_event_mean 0.111 µs, owner_acl_mean 0.148 µs, owner_event_mean 0.608 µs |
| `1796970287571737987-c8282741` | 2026-12-11 | 3-1 | `a4dbfc748a51` | returned | passed | run_total 24.2 s, phy_tx 2, phy_rx 2, octets_tx 251 B, octets_rx 251 B, duration_tx 2120 µs, duration_rx 2120 µs, notification_bytes 65536 B, command_bytes 65536 B, notification_rate 67832 B/s, command_rate_at_peer 89949.1 B/s, notification_span 962555 µs, peer_command_span 725878 µs, hci_event_mean 0.118 µs, hci_acl_mean 0.09 µs, uart_interrupts 2289, notification_drops 0, initial_interval 13.75 ms, final_interval 50 ms |
| `1796970631258536557-81605fba` | 2026-12-11 | 3-3 | `90300f00f4c5` | returned | failed | run_total 36.204 s, acl_encrypted 1, fresh_bonds 1, streaming_event 1, matching_configuration 0, application_elapsed 12.2119 s, peer_packets 0 |
| `1796970900067983872-9499a82c` | 2026-12-11 | 3-3 | `3ddf89bc640f` | watchdog-reset | failed | run_total 42.013 s, at_responses 0, pcm_samples 0, classic_owner_failure 1.96294e+09 |
| `1796971165895916379-3011232b` | 2026-12-11 | 3-1 | `d51cfe1c2c7a` | returned | passed | run_total 37.61 s, acl_encrypted 1, fresh_bonds 1, accepted_responses 2, peer_play_calls 1, application_elapsed 12.8992 s, normal_return 1 |
| `1796971793087052216-52aa66ce` | 2026-12-11 | 3-3 | `4c7ad10bcfd6` | returned | passed | run_total 38.331 s, fresh_bonds 1, acl_encrypted 1, sbc_frames 4, sbc_bytes 332 B, application_elapsed 12.8181 s, normal_return 1 |
| `1796971889848444534-2a79db25` | 2026-12-11 | 3-3 | `4c7ad10bcfd6` | watchdog-reset | failed | run_total 68.055 s, peer_admitted 1, peer_media_packets 0, classic_owner_failure 1.15763e+09 |
| `1796972069762688822-0328a41f` | 2026-12-11 | 3-3 | `7758966c4df5` | returned | failed | run_total 36.527 s, acl_encrypted 1, at_responses 4, pcm_packets 14, loss_packets 5, pcm_samples 512, pcm_mean_absolute 0, peer_pcm_samples 1200, normal_return 1 |
| `1796972194225097177-8f31be48` | 2026-12-11 | 3-3 | `bc7cbd1672c8` | returned | passed | run_total 37.507 s, fresh_bonds 1, classic_channels 2, descriptor_bytes 94 B, keyboard_reports 1, gamepad_reports 1, application_elapsed 13.3484 s, normal_return 1 |
| `1796972352674485832-47f4fd54` | 2026-12-11 | 3-3 | `41dbf3a211c2` | watchdog-reset | failed | run_total 66.159 s, lower_error 1, acl_step 2, role_packets 0, fresh_fel 1 |
| `1796972558013695821-11f737cf` | 2026-12-11 | 3-3 | `7758966c4df5` | returned | passed | run_total 37.734 s, fresh_bonds 1, acl_encrypted 1, at_responses 4, peer_pcm_packet_bytes 48 B, peer_pcm_packet_interval 3 ms, pcm_packets 9, pcm_samples 512, lost_packets 0, mean_absolute 3694, tone_correlation 1409, application_elapsed 12.9066 s, normal_return 1 |
| `1796972805845895866-27a911ba` | 2026-12-11 | 3-1 | `1383e9e6bd17` | returned | passed | run_total 23.054 s, rx_phy 2, tx_phy 2, link_layer_octets 251 B, board_received 65536 B, peer_received 65536 B, board_payload_rate 75862 B/s, peer_payload_rate 83839.5 B/s, hci_event_cpu 0.115513 us, hci_acl_cpu 0.086723 us, owner_event_cpu 0.397989 us, owner_acl_cpu 1.02274 us, app_latency_mean 14.7387 us, app_latency_max 17.6667 us, dropped 0, normal_return 1 |
| `1796972982931603844-5f5b7260` | 2026-12-11 | 3-3 | `1028462945e4` | watchdog-reset | failed | run_total 65.634 s, acl_stage 1, h4_error 0, uart_error 0, launch_time 52.4248 s, fresh_fel 1 |
| `1796973535090467211-f702d57e` | 2026-12-11 | 3-3 | `717079275198` | watchdog-reset | failed | run_total 77.851 s, fresh_bonds 1, media_packets 0, fresh_fel 1 |
| `1796973866267385981-041e53a2` | 2026-12-11 | 3-3 | `717079275198` | returned | passed | run_total 68.116 s, signaling_delay 30 s, encrypted_channels 2, fresh_bonds 1, sbc_frames 4, sbc_bytes 332 B, rtp_packets 1, application_media 42.7442 s, normal_return 1 |
| `1796974203954916736-3ba982c9` | 2026-12-11 | 3-3 | `7addeb700ac0` | returned | passed | run_total 44.111 s, fresh_bonds 1, media_frames 0, app_status 11, application_elapsed 19.5673 s, normal_return 1 |
| `1796974807383920394-e66335a3` | 2026-12-11 | 3-1 | `62ba0961a294` | returned | passed | run_total 36.745 s, http_body 9e+07 B, http_body_time 2843.09 ms, http_rate 253.245 Mbit/s, rx_dropped 0, tcp_out_of_order 13, owner_share 38.4 %, sdio_blocks_per_read 13.58 |
| `1796976459415855391-07f3683c` | 2026-12-11 | 3-3 | `8d9a23d03a59` | returned | passed | run_total 66.358 s, signaling_delay 30 s, fresh_bonds 1, sbc_frames 4, sbc_bytes 332 B, application_media 41.9548 s, normal_return 1 |
| `1796976562151652591-a0343b83` | 2026-12-11 | 3-1 | `fe9ae247131a` | failure-return | inconclusive | run_total 23.758 s, result_capacity 712 B, required_stream_result 776 B |
| `1796976620027470008-28db460e` | 2026-12-11 | 3-1 | `3cc26bec999f` | returned | failed | run_total 59.848 s, socket_cap 240 Mbit/s, lan_download 16.438 Mbit/s, lan_steady_download 16.357 Mbit/s, body_bytes 1.29162e+07 B, kernel_pacing_median 22.093 Mbit/s, kernel_pacing_max_sample 127.281 Mbit/s, sender_retransmissions 149, sender_data_segments 9070, sender_median_cwnd 8 segments, sender_median_rtt 5327 µs, receiver_window_limited 0 µs, sender_buffer_limited 0 µs, board_rx_drops 0 |
| `1796976692889828909-92f8f932` | 2026-12-11 | 3-1 | `fe9ae247131a` | returned | passed | run_total 23.008 s, rx_phy 2, tx_phy 2, link_layer_octets 251 B, board_received 65536 B, peer_received 65536 B, board_payload_rate 76482.9 B/s, peer_payload_rate 83590.4 B/s, hci_event_cpu 0.104552 us, hci_acl_cpu 0.098305 us, owner_event_cpu 0.406151 us, owner_acl_cpu 0.973023 us, app_latency_mean 14.5767 us, app_latency_max 15.375 us, dropped 0, normal_return 1 |
| `1796976702543184366-64a017bb` | 2026-12-11 | 3-1 | `3cc26bec999f` | returned | inconclusive | run_total 68.841 s, socket_cap 320 Mbit/s, lan_download 16.25 Mbit/s, lan_steady_download 16.289 Mbit/s, body_bytes 1.25252e+07 B, kernel_pacing_median 21.722 Mbit/s, kernel_pacing_max_sample 93.547 Mbit/s, sender_retransmissions 143, sender_data_segments 8794, sender_median_cwnd 8 segments, sender_median_rtt 5514 µs, receiver_window_limited 0 µs, sender_buffer_limited 0 µs, board_rx_drops 0 |
| `1796981362451654746-ee590f71` | 2026-12-11 | 3-1 | `c95b06521c79` | returned | passed | run_total 28.095 s, configured_baud 3.125e+06 baud, uart_source 5e+07 Hz, hci_ready_from_open 59589 us, notifications 100, payload_bytes 20000 B, payload_rate 157222 B/s, uart_interrupts 324, uart_rx 22923 B, uart_tx 872 B, normal_return 1 |
| `1796981730829328184-24858bd6` | 2026-12-11 | 3-3 | `6a3040d35a96` | returned | inconclusive | run_total 35.951 s, first_serial_bytes 667 B, fixture_status 11 |
| `1796981821897474743-2cf29d6f` | 2026-12-11 | 3-3 | `6a3040d35a96` | returned | passed | run_total 36.778 s, configured_baud 1.5e+06 baud, verified_payload 32768 B, payload_rate 85552.9 B/s, l2cap_rx_mtu 672 B, l2cap_tx_mtu 1021 B, rfcomm_n1 667 B, rfcomm_rx_frames 50, rfcomm_credit_window 4, rfcomm_grants 50, empty_credit_us 866 us, max_empty_credit_us 80 us, hci_tx_acl_limit 1021 B, hci_tx_acl_credits 9, hci_tx_acl_sampled_peak 4, uart_rx_wire 33865 B, uart_rx_wire_busy 57.43 %, peer_enqueue 125122 us, peer_would_block 0, normal_return 1 |
| `1796981925818874050-1568f443` | 2026-12-11 | 3-3 | `096b56a21ac2` | returned | passed | run_total 36.924 s, configured_baud 3.125e+06 baud, verified_payload 32768 B, payload_rate 165328 B/s, l2cap_rx_mtu 672 B, l2cap_tx_mtu 1021 B, rfcomm_n1 667 B, rfcomm_rx_frames 50, rfcomm_credit_window 4, rfcomm_grants 50, empty_credit_us 0 us, hci_tx_acl_limit 1021 B, hci_tx_acl_credits 9, hci_tx_acl_sampled_peak 2, uart_rx_wire 33873 B, uart_rx_wire_busy 52.2 %, peer_enqueue 76224 us, peer_would_block 0, normal_return 1 |
| `1796982037729993630-85ac353a` | 2026-12-11 | 3-1 | `895fb2bf5b44` | returned | failed | run_total 20.969 s, configured_baud 3.125e+06 baud, initial_interval 13.75 ms, requested_interval 7.5 ms, peer_request_min 30 ms, peer_request_max 50 ms, peer_requests_rejected 1, update_command_status 0, update_completion_status 0, update_interval 13.75 ms, update_latency 0, stream_bytes_received 0 B, stream_bytes_sent 0 B, normal_return 1 |
| `1796982443528697982-34595b42` | 2026-12-11 | 3-1 | `10e1a0f6bac5` | returned | passed | run_total 22.54 s, configured_baud 3.125e+06 baud, held_interval 13.75 ms, peripheral_latency 0, peer_requests_rejected 1, timing_generation_start 3, timing_generation_end 3, tx_phy 2, rx_phy 2, tx_link_octets 251 B, rx_link_octets 251 B, received_payload 65536 B, transmitted_payload 65536 B, received_rate 135213 B/s, transmitted_rate_at_peer 131877 B/s, notification_drops 0, normal_return 1 |
| `1796982544313992563-dd65a482` | 2026-12-11 | 3-3 | `b37cc3ca3656` | returned | passed | run_total 36.821 s, configured_baud 3.125e+06 baud, verified_payload 32768 B, payload_rate 161616 B/s, request_to_last 227960 us, request_to_first 31470 us, uart_rx_wire_busy 47.03 %, uart_rx_wire 33500 B, uart_tx_wire 455 B, l2cap_rx_mtu 1017 B, l2cap_tx_mtu 1021 B, rfcomm_n1 1012 B, rfcomm_rx_frames 33, rfcomm_credit_window 4, rfcomm_grants 33, empty_credit_us 451 us, hci_tx_acl_limit 1021 B, hci_tx_acl_credits 9, hci_tx_acl_sampled_peak 4, peer_enqueue 71723 us, peer_would_block 0, normal_return 1 |
| `1796982793670046270-df1ac005` | 2026-12-11 | 3-3 | `cd7b829fcd5f` | returned | passed | run_total 40.418 s, configured_baud 3.125e+06 baud, verified_payload 524288 B, payload_rate 164731 B/s, request_to_last 3.20339e+06 us, request_to_first 24753 us, uart_rx_wire 541774 B, uart_tx_wire 11123 B, uart_rx_wire_busy 54.12 %, l2cap_rx_mtu 672 B, l2cap_tx_mtu 1021 B, rfcomm_n1 667 B, rfcomm_rx_frames 795, rfcomm_credit_window 4, rfcomm_grants 795, empty_credit_us 0 us, hci_tx_acl_limit 1021 B, hci_tx_acl_credits 9, hci_tx_acl_sampled_peak 3, peer_enqueue 3.08285e+06 us, peer_would_block 0, normal_return 1 |
| `1796982914532255773-4284d079` | 2026-12-11 | 3-3 | `b37cc3ca3656` | returned | passed | run_total 40.085 s, configured_baud 3.125e+06 baud, verified_payload 524288 B, payload_rate 155370 B/s, request_to_last 3.38564e+06 us, request_to_first 17711 us, uart_rx_wire 535887 B, uart_tx_wire 7371 B, uart_rx_wire_busy 50.65 %, l2cap_rx_mtu 1017 B, l2cap_tx_mtu 1021 B, rfcomm_n1 1012 B, rfcomm_rx_frames 527, rfcomm_credit_window 4, rfcomm_grants 527, empty_credit_us 6745 us, hci_tx_acl_limit 1021 B, hci_tx_acl_credits 9, hci_tx_acl_sampled_peak 4, peer_enqueue 3.28008e+06 us, peer_would_block 0, normal_return 1 |
| `1796982983692025351-2701c6f9` | 2026-12-11 | 3-1 | `29216fc0ea81` | returned | failed | run_total 21.998 s, configured_baud 3.125e+06 baud, initial_interval 45 ms, requested_interval 7.5 ms, update_command_status 0, update_completion_status 0, update_interval 13.75 ms, update_latency 0, tx_phy 2, rx_phy 2, tx_link_octets 251 B, rx_link_octets 251 B, stream_bytes_received 0 B, stream_bytes_sent 0 B, normal_return 1 |
| `1796983320498800501-e7b44724` | 2026-12-11 | 3-3 | `5429707737a0` | returned | passed | run_total 39.326 s, configured_baud 3.125e+06 baud, verified_payload 524288 B, payload_rate 201021 B/s, request_to_last 2.62077e+06 us, request_to_first 17675 us, uart_rx_wire 534527 B, uart_tx_wire 4991 B, uart_rx_wire_busy 65.27 %, l2cap_rx_mtu 1017 B, l2cap_tx_mtu 1021 B, rfcomm_n1 1012 B, rfcomm_rx_frames 527, rfcomm_credit_window 8, rfcomm_grant_frames 359, rfcomm_grants 527, empty_credit_us 5662 us, hci_tx_acl_limit 1021 B, hci_tx_acl_credits 9, hci_tx_acl_sampled_peak 4, peer_enqueue 2.54314e+06 us, peer_would_block 0, normal_return 1 |
| `radio-host-uplink-counters` | 2026-12-11 |  | `` | not-run | passed | live_internet_bytes_retransmitted 1.57 %, tcp_segments_retransmitted_since_boot 554763 segments, tcp_segments_sent_since_boot_approx 3.76e+07 segments, tcp_retransmission_rate_since_boot 1.47 %, wireless_frames_failed_after_retries 181 frames |
| `radio-lan-sender-window` | 2026-12-11 |  | `` | not-run | passed | lan_download 36.479 Mbit/s, sender_retransmissions 354, sender_data_segments 19732, sender_median_cwnd 23 segments, sender_median_rtt 6407 µs, receiver_window_limited 0 µs, sender_buffer_limited 0 µs |
| `1797051306401857878-6831e59b` | 2026-12-12 | 3-3 | `0f53d0be5402` | returned | passed | run_total 38.845 s, payload_rate 252442 B/s, verified_payload 524288 B, grant_frames 66, fifo_cpu 368 ns/B |
| `1797054088553043283-bbda8065` | 2026-12-12 | 3-3 | `e7b4e7b32e09` | returned | passed | run_total 39.35 s, payload_rate 141400 B/s, verified_payload 524288 B, fifo_services 203851 |
| `1797054398757697837-117d942d` | 2026-12-12 | 3-1 | `56088d529e1f` | returned | passed | run_total 25.38 s, board_rx 67455 B/s, board_tx 67553 B/s, rx_burst_max 34, rx_events 19 |
| `1797056610930089671-00c5b9ee` | 2026-12-12 | 3-1 | `d00150d32e1c` | returned | passed | run_total 31.827 s, dhcp_ack 2015 ms, dhcp_discovers 2, dns_query_after_ack 3 ms, dns_response_after_query 25 ms, dns_retries 0, owner_stall_max 8.7 ms |
| `1797058744004528048-8945b67a` | 2026-12-12 | 3-3 | `205e73b6a930` | returned | passed | run_total 42.497 s, payload_rate 154000 B/s, verified_payload 524288 B, acl_tx_peak 9, fifo_services 3126, fifo_cpu 362 ns/B |
| `1797058886814045282-7eea4d55` | 2026-12-12 | 3-3 | `205e73b6a930` | returned | passed | run_total 38.993 s, payload_rate 250900 B/s, verified_payload 524288 B, fifo_cpu 367 ns/B |
| `1797062329099425729-5f925144` | 2026-12-12 | 3-1 | `163ee37db3b0` | returned | passed | run_total 30.662 s, dhcp_ack 2018 ms, dns_query_after_ack 5 ms, dns_response_after_query 30 ms, dns_retries 0 |
| `1797062392692812435-fb8305e1` | 2026-12-12 | 3-1 | `d29d0740d95b` | returned | passed | run_total 38.658 s, us_connect 2505.6 ms, us_first 2554.6 ms, recovered_transfer 9e+07 B, recovered_rate 273.4 Mbit/s, dns_lookups 2, rx_dropped 0 |
| `1797063179134007183-cfaf1b97` | 2026-12-12 | 3-3 | `106a64985efe` | returned | passed | run_total 40.611 s, payload_rate 140900 B/s, verified_payload 524288 B, peer_edr_3m 0, local_edr_3m 1, link_quality 255, failed_contacts 0, nocp_gap_mode 4.5 -7ms |
| `1797067490294215439-23f5316c` | 2026-12-12 | 3-1 | `70c20f2f80c7` | host-error | passed | run_total 30.668 s, ce_blocks 12, ce_irqs 12, ce_wait_wakes 25, dns_retries 0, dns_query_after_ack 4 ms |
| `1797067569177808947-3d64debb` | 2026-12-12 | 3-1 | `54cb72b72dac` | returned | passed | run_total 38.64 s, ce_blocks 13, ce_irqs 13, ce_wait_wakes 26, ce_wait_timer_wakes 13, us_connect 2510.8 ms, recovered_rate 270.6 Mbit/s |
| `1797069951820872309-c254d72e` | 2026-12-12 | 3-1 | `5b3165b59fda` | returned | passed | run_total 26.13 s, board_rx 78300 B/s, board_tx 114600 B/s, rx_burst_max 34, rx_events 13, peer_notify_span 7.55 ms |
| `1797069995039799976-bf3625f4` | 2026-12-12 | 3-1 | `5b3165b59fda` | returned | passed | run_total 26.077 s, board_rx 117200 B/s, board_tx 134800 B/s, rx_burst_max 8, rx_events 36 |
| `1797105496821574074-2d6e29d8` | 2026-12-12 | 3-3 | `93a4cb851b8e` | returned | passed | run_total 25.725 s, peer_reads 4, peer_matching_writes 1, peer_notifications_sent 100, peer_disconnections 1 |
| `1797105603368711396-385e2977` | 2026-12-12 | 3-3 | `93a4cb851b8e` | returned | passed | run_total 30.262 s, peer_hid_links 2, peer_reports_sent 4 |
| `1797105711771443562-cdac0474` | 2026-12-12 | 3-1 | `93a4cb851b8e` | returned | passed | run_total 55.148 s, matching_writes 1 |
| `1797105741838417981-75a96d3b` | 2026-12-12 | 3-3 | `93a4cb851b8e` | returned | passed | run_total 25.081 s, peak_links 2, overlapping_operation_rounds 3, read_bytes_per_peer 300 |
| `1797105822327007436-fc37f1b4` | 2026-12-12 | 3-3 | `93a4cb851b8e` | returned | passed | run_total 24.49 s |
| `1797105889107150935-016fd971` | 2026-12-12 | 3-3 | `93a4cb851b8e` | returned | passed | run_total 35.119 s, exact_serial_receive_bytes 524288 |
| `1797105960151082615-613dba7f` | 2026-12-12 | 3-3 | `93a4cb851b8e` | returned | passed | run_total 24.533 s |
| `1797106016928408090-742e4dd4` | 2026-12-12 | 3-3 | `93a4cb851b8e` | returned | passed | run_total 33.53 s, sbc_frames 4, sbc_bytes 332 |
| `1797106080284418109-3dc2f355` | 2026-12-12 | 3-3 | `93a4cb851b8e` | returned | passed | run_total 26.133 s |
| `1797106130390980930-76974796` | 2026-12-12 | 3-3 | `93a4cb851b8e` | returned | passed | run_total 33.919 s, tone_hz 500 Hz, capture_samples 512, capture_sample_rate 8000 Hz, capture_packets_lost 0 |
| `1797106193970173734-154be66d` | 2026-12-12 | 3-3 | `93a4cb851b8e` | returned | passed | run_total 24.101 s, receive_bytes 65536, transmit_bytes 65536 |
| `1797804021558677094-7ecd18e2` | 2026-12-20 | 3-3 | `0bea74c6e272` | left-running | passed | run_total 13.458 s, stage2_handoff 7.948 s, volume_mounted 8.644 s, radio_power_on 8.954 s, radio_firmware_ready 9.157 s, wifi_associated 14.846 s, address_leased 16.869 s |
| `1797806160212319069-16f1add0` | 2026-12-20 | 3-3 | `c136beb1a83d` | left-running | passed | run_total 6.177 s, stage2_handoff 0.68 s, volume_mounted 1.378 s, radio_power_on 1.685 s, radio_firmware_ready 1.886 s, wifi_scan_started 2.956 s, wifi_scan_done 7.099 s, wifi_connecting 7.099 s, wifi_handshake_started 7.541 s, wifi_associated 7.586 s, address_leased 9.615 s |
| `1797809231345106297-c73b50e5` | 2026-12-20 | 3-3 | `88f9176e07c8` | left-running | passed | run_total 6.148 s, stage2_handoff 0.68 s, card_open_started 0.732 s, card_identified 1.365 s, volume_mounted 1.371 s, radio_power_on 1.463 s, radio_firmware_ready 1.664 s, wifi_scan_started 2.734 s, wifi_scan_done 6.876 s, wifi_connecting 6.876 s, wifi_handshake_started 7.332 s, wifi_associated 7.377 s, address_leased 9.4 s |
| `1797811663189660166-e312c061` | 2026-12-21 | 3-3 | `c00765af48fa` | left-running | passed | run_total 6.137 s, stage2_handoff 0.681 s, card_open_started 0.733 s, card_identified 0.89 s, volume_mounted 0.895 s, radio_power_on 0.991 s, radio_firmware_ready 1.192 s, wifi_init_started 1.197 s, wifi_firmware_configured 2.259 s, wifi_scan_started 2.259 s, wifi_scan_done 6.402 s, wifi_connecting 6.402 s, wifi_handshake_started 6.848 s, wifi_associated 6.886 s, address_leased 8.909 s |
| `1797811693943024887-bd51df49` | 2026-12-21 | 3-3 | `c00765af48fa` | no-return | passed | run_total 163.766 s, stage2_handoff 0.69 s, volume_mounted 0.903 s, radio_firmware_ready 1.192 s, wifi_firmware_configured 2.259 s, wifi_scan_done 2.374 s, wifi_connecting 2.374 s, wifi_handshake_started 2.793 s, wifi_associated 2.831 s, address_leased 3.861 s |
| `1797816543165105209-5f9dbd5f` | 2026-12-21 | 3-3 | `c8d0f44afa10` | left-running | passed | run_total 6.189 s, stage2_handoff 0.681 s, volume_mounted 1.365 s, radio_firmware_ready 1.853 s, wifi_init_started 1.858 s, wifi_firmware_configured 2.922 s, wifi_scan_done 3.037 s, wifi_connecting 3.037 s, wifi_handshake_started 3.55 s, wifi_associated 3.579 s, address_leased 4.598 s, wifi_config_total 1.064 s, wifi_config_calibrate 1.0616 s |
| `1797817209169266198-e3fe4edd` | 2026-12-21 | 3-3 | `6eb4b70cc997` | left-running | passed | run_total 6.131 s, stage2_handoff 0.681 s, card_identified 0.9 s, volume_mounted 0.905 s, radio_firmware_ready 1.204 s, wifi_firmware_configured 2.27 s, wifi_scan_done 2.385 s, wifi_connecting 2.385 s, wifi_handshake_started 2.769 s, wifi_associated 2.817 s, dhcp_first_request 2.8173 s, dhcp_second_request 2.9422 s, dhcp_ack_received 2.9675 s, address_leased 2.968 s |
| `1797920399230839474-6037ddf3` | 2026-12-21 | 3-3 | `c230bebb51cf` | returned | passed | run_total 19.407 s, scan_to_reopen 1.1096e+06 µs, rescan 100475 µs, restarts 1, first_status 31, second_status 0 |
| `1797924684646958123-c75fbb9d` | 2026-12-22 | 3-3 | `21eca28c615b` | returned | passed | run_total 20.275 s, setup 2.00553e+06 µs, rescan 100626 µs, setup_tx 11 bytes, rescan_tx 23 bytes, reports 0, restarts 0 |
<!-- evidence-table:end -->
