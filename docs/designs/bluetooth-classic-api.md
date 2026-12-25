# Classic Bluetooth application profiles

The shared radio owner task drives Bluetooth Classic (Basic Rate and Enhanced
Data Rate, BR/EDR) profiles over Universal Asynchronous Receiver-Transmitter 1
(UART1). Applications declare the profiles they need in
[include/sunstone_classic.h](../../include/sunstone_classic.h), choosing any
combination of Human Interface Device (HID) host, Serial Port Profile (SPP),
Advanced Audio Distribution Profile (A2DP) source or sink, Audio/Video Remote
Control Profile (AVRCP) controller, and Hands-Free Profile (HFP) Audio Gateway.
The declaration sets Asynchronous Connection-Less (ACL) link, Logical Link
Control and Adaptation Protocol (L2CAP) channel, synchronous link, and pairing
counts so the radio owner can allocate protocol tables once from the unified
memory ledger, while the application supplies the shared event and payload
storage it will consume.

The Bluetooth service starts automatically when an image links
`ss_bluetooth_classic` (or calls `ss_bluetooth_declare` at run time) or on the
first Bluetooth call ([apps/os/bluetooth.c](../../apps/os/bluetooth.c)). An
application can declare Classic alone or alongside Bluetooth Low Energy (LE).
The radio owner serves one Classic peer at a time. After
`SS_CLASSIC_DISCONNECTED` arrives with `restored == 0`, the owner has retired
all transfers and cleared its link keys, and the application may discover or
connect a new peer on any declared profile.

For `SS_CLASSIC_HFP_AG`, the gateway keeps its configured peer and link key
across temporary disconnections, reporting `SS_CLASSIC_DISCONNECTED` with
`restored == SS_CLASSIC_RECONNECTING` and reconnecting automatically. Call
`ss_classic_disconnect` to end the HFP session and disable page scan.

## Connecting and reading input

Applications can discover nearby devices before selecting a peer or connect
directly in one step.

- **Explicit discovery (`ss_classic_discover`).** Starts a General Inquiry for
  1 through `0x30` periods (1.28 s each) and can filter by 128-bit service
  universally unique identifier (UUID), 24-bit Class of Device, or both
  (matching either unless `SS_CLASSIC_FILTER_ALL` is set). Each
  `SS_CLASSIC_DISCOVERED` event begins with `struct ss_classic_discovered`
  (address, page scan mode, clock offset, Class of Device, flags, and optional
  Received Signal Strength Indicator, RSSI) followed by UTF-8 name bytes.
  Declaring `payload_bytes >= SS_CLASSIC_DISCOVERED_BYTES` avoids truncating
  248-byte Bluetooth names. Later reports for the same address publish updates
  only when they supply a new name, UUID match, or stronger RSSI. Setting
  `SS_CLASSIC_DISCOVER_RESOLVE_NAMES` issues `HCI Remote Name Request`
  (`0x0419`) after inquiry completes for unnamed responders, ordering UUID
  matches first and strongest RSSI within each group. `SS_CLASSIC_DISCOVERY_DONE`
  closes the search. To stop early and connect a found device, call
  `ss_classic_disconnect`, wait for `SS_CLASSIC_DISCOVERY_DONE`, and call
  `ss_classic_connect` with the peer's paging parameters.
- **Automatic discovery and connect (`ss_classic_connect_discovered`).** Runs
  inquiry for a requested service UUID and connects the strongest matching peer
  within one timeout budget. Inquiry reports stay internal, and finding no
  match ends with `SS_CLASSIC_DISCONNECTED` and status
  `SS_CLASSIC_INQUIRY_UNMATCHED`.
- **Direct connection (`ss_classic_connect`).** Pages a known peer address and
  opens the chosen profile. Pass saved `struct ss_classic_bond` keys to
  restore encryption. Setting `restore_only` suppresses profile events unless
  authentication and encryption succeeded with a restored key. Fresh pairing
  delivers `SS_CLASSIC_BONDED` with the 16-byte link key for the application to
  save via [include/sunstone_bonds.h](../../include/sunstone_bonds.h).

If pairing or authentication fails, the owner closes the ACL link and publishes
`SS_CLASSIC_DISCONNECTED` with the Host Controller Interface (HCI) status. A
page failure reports the HCI status directly because no ACL handle opened.
After an ACL attempt, the disconnect payload holds `struct
ss_classic_pairing_trace` (observed pairing stages, local and remote
input/output, IO, and authentication requirements, and pairing/authentication
statuses, with no addresses, passkeys, or keys). If the operation budget expires after
`Authentication Requested` was accepted, the owner disconnects the ACL link and
reports `SS_CLASSIC_OPERATION_TIMEOUT`.

During setup, the radio task advances HCI, ACL, and L2CAP before the selected
profile. Fresh pairing uses General Bonding (Bluetooth Core 5.4 Vol 3 Part C
§6.5.3.1), authenticating and encrypting the ACL link before Service Discovery
Protocol (SDP) lookup. By default, the HID host opens the HID control channel
and then the interrupt channel. Setting `peer.accept_hid_channels = 1` and
declaring at least three L2CAP channels (so SDP can run alongside HID) permits
the authenticated peer to initiate the control and interrupt channels in order.
In both modes, `SS_CLASSIC_HID_DESCRIPTOR` arrives before
`SS_CLASSIC_CONNECTED` and any `SS_CLASSIC_HID_REPORT`. The SPP client resolves
the Radio Frequency Communication (RFCOMM) server channel over SDP and
exchanges serial data over RFCOMM. A
confirmed profile opening refusal tears down L2CAP and ACL and reports
`SS_CLASSIC_PROFILE_REFUSED`.

One consumer task (main or a worker) sleeps on
`ss_classic_event_wait_until(until_us)`, borrows the oldest event with
`ss_classic_event()`, copies any payload or bond key it wants to keep, and
returns the slot with `ss_classic_event_release(ev)`. Releasing a bond event
zeroes its key bytes in the queue. Send HID output reports, SPP frames, A2DP
frames, AVRCP commands, or HFP voice-recognition toggles with
`ss_classic_send(data, bytes, timeout_us)`, capping frame length to
`ss_classic_tx_mtu()` once `SS_CLASSIC_CONNECTED` arrives. For SPP, declare the
outbound window in `transmit_slots` (`SS_BLUETOOTH_CLASSIC_PROFILES_TX`,
defaulting to `events` in `SS_BLUETOOTH_CLASSIC_PROFILES`). The owner caps that
window by the controller's Classic ACL buffers and `BT_ACL_TX_SLOTS`, allocates
RFCOMM and L2CAP transmit slots from the ledger, accepts the next
`ss_classic_send` as soon as a slot is free, and delivers
`SS_CLASSIC_TRANSMITTED` in order as `Number Of Completed Packets` retires each
frame.

Declare the profile at file scope. Start from the application task once
the radio is ready. A return of `0` means busy. Wait for readiness and
retry within the application deadline. Stop on a negative result.
See the [working example](../../apps/all-services/main.c) for request and event handling.

The HID adaptation follows ESP-IDF v5.5.1 Bluedroid's HID Protocol (HIDP)
dispatch and HID Profile 1.1.1 §5.2.2 channel order, and SPP follows Bluedroid's
SDP channel selection. Third-party notices and pinned revisions live in
[NOTICE](../../NOTICE) and [sources.lock.json](../../sources.lock.json).

## Audio and media controls

A2DP source and sink negotiate Subband Codec (SBC) parameters over Audio/Video
Distribution Transport Protocol (AVDTP). The SDK delivers the four SBC
information bytes in `SS_CLASSIC_AUDIO_CONFIG` before media packets on every
stream, including when a peer reuses an open signalling channel across streams.
For an A2DP source, `event->status` and `ss_classic_tx_mtu()` report the
smaller of the declared payload capacity and the peer's maximum after the
13-byte Real-Time Transport Protocol (RTP) and SBC header
(`SS_CLASSIC_AUDIO_HEADER`). Submit whole SBC frames within that size. A
nonzero `SS_CLASSIC_TRANSMITTED` status indicates send failure, including a
queued packet dropped during stream closure. An A2DP sink receives whole SBC
frames along with frame count and lost RTP packet count. Peer disconnection
retires channels and delivers the HCI reason, while setup timeout closes the
link with `SS_CLASSIC_OPERATION_TIMEOUT`.

Including `SS_CLASSIC_AVRCP` in the declaration enables media controls on the
same authenticated connection (or standalone). Send two bytes (operation ID and
released flag) through `ss_classic_send`, and read the peer's response status
in `SS_CLASSIC_TRANSMITTED`.

## Hands-Free audio capture over the radio owner

The HFP Audio Gateway captures microphone audio from a Hands-Free headset.
Applications declare synchronous link capacity with
`SS_BLUETOOTH_CLASSIC_SYNC_PROFILES` and select `SS_CLASSIC_HFP_AG`. Before
connecting, the radio owner verifies synchronous HCI command and buffer
support, configures the event mask, reads the controller's Connection Accept
Timeout, and enables and reads back synchronous flow control and erroneous-data
reporting (`bt_hci_configure_outgoing_audio`), enabling page scan after
security setup so the headset can reconnect.

Because the radio owner services Bluetooth after its Wi-Fi pass, a UART1
interrupt can wait for an entire Wi-Fi pass (longer than the 410 µs required to
fill half the 256-byte first-in, first-out, FIFO, buffer at 3.125 Mbaud). Hardware Request to Send and Clear
to Send (RTS/CTS) flow control pauses the controller whenever the receive FIFO
reaches its half-full trigger (A733 User Manual §18.10.9.9), preventing byte
loss, while any overrun still faults as a line error. The interrupt-to-service
bound is the radio task's 1 s supervision window (`apps/os/os-services.h`),
checked from interrupt arrival through Generic Interrupt Controller (GIC) rearm. Incoming ACL admission checks
that the 2 s response timeout plus the receive latency (1 s service plus four
half-FIFO trigger intervals) remains under the controller's Connection Accept
Timeout (5 s by default).

A fault in the HFP stack closes UART1 by de-asserting RTS so streaming
synchronous audio stops cleanly, waiting for an idle line, flushing, draining,
and resetting UART1 before radio power-off ends controller links. Synchronous
worker fault details encode the Synchronous Connection-Oriented (SCO) error,
link phase, ACL state, and failing identity check.

After ACL encryption succeeds, the owner discovers the Hands-Free SDP record
(selecting a specific RFCOMM channel 1 through 30 when `peer.hfp_rfcomm_channel`
is nonzero) and runs the HFP 1.9 service-level AT exchange. It opens a
synchronous link for narrowband Continuously Variable Slope Delta (CVSD, 8 kHz)
or wideband modified Sub-Band Codec (mSBC, 16 kHz, when `SS_CLASSIC_HFP_WIDEBAND`
is enabled), delivers `SS_CLASSIC_AUDIO_CONFIG` with the sample rate, and
streams signed 16-bit little-endian mono pulse-code modulation (PCM) in
`SS_CLASSIC_HFP_PCM`. On shutdown, the gateway holds the authenticated RFCOMM
channel until the synchronous link and its packets retire, then closes RFCOMM,
L2CAP, and ACL ([bluetooth-hfp.md](../bluetooth-hfp.md),
[bluetooth-audio.md](../bluetooth-audio.md)).

## Qualification

Case 4 of `bluetooth-check` exercises Classic HID and SPP using
`ss_classic_connect_discovered` (profile `0x81` selects device-initiated HID
channels). Host tests (`checks/bt-classic-owner.c` and related checks) verify
SDP parsing, HID channel order and reports, RFCOMM channel selection, inquiry
filtering, Extended Inquiry Result (EIR) name parsing, Remote Name Request
resolution, deduplication, and early cancellation.

For SPP throughput measurements, supplying a 4-byte `/input/expected` file
selects an ordered receive stream from BlueZ, and an 8-byte file with zero
first selects a transmit stream to BlueZ, alongside core-0 HCI and ACL dispatch
timings. SPP sizes its receive Maximum Transmission Unit (MTU) from the application's
payload declaration, L2CAP Protocol Data Unit (PDU) store, controller ACL
buffer size, and H4 receive capacity (`SS_CLASSIC_L2CAP_MTU_MAX + 4` bytes) and
allocates RFCOMM receive slots from the declared `events` count. When more than
four receive slots are declared, RFCOMM grants the full initial window after
Parameter Negotiation (PN) and then coalesces credit-grant Unnumbered
Information with Header check (UIH) frames in quarter-window batches while
keeping at least half the window open at the peer. Case 4 declares 32 receive slots
(about 32 KiB, coalescing 8-credit grants).

The AIC8800D80 reports 1,021-byte Classic ACL buffers and nine transmit
credits. Host-to-controller traffic uses those credits, while receive backpressure
uses UART1 RTS/CTS because the controller refuses `HCI Host Buffer Size` with
status `0x11`. A 667-byte RFCOMM frame (676 ACL bytes) fits in one 679-byte
2-DH5 baseband packet, and a 1,012-byte RFCOMM frame (1,021 ACL bytes) fits in
one 3-DH5 packet (Core 5.4 Vol 2 Part B Table 6.8). On the board, encrypted SPP
sustained 201,021 payload bytes per second over a 512 KiB receive stream at
3.125 Mbaud with 1,012-byte frames and eight receive slots
([radio evidence](../evidence/radio.jsonl)).

Cases 5 and 6 of `bluetooth-check` qualify Classic media and HFP against
emulated BlueZ peers ([docs/evidence/radio.jsonl](../evidence/radio.jsonl)).

- **AVRCP controller.** Received accepted Play press and release responses, and
  the peer recorded one Play call.
- **Classic HID host.** Verified a 94-byte HID descriptor and received both a
  keyboard report and a gamepad report over device-initiated encrypted
  channels.
- **A2DP source and sink.** Transferred and verified four 48 kHz joint-stereo
  SBC frames (332 compressed bytes) in each direction over encrypted AVDTP.
- **HFP Audio Gateway.** Completed four AT exchanges and captured 512
  contiguous 8 kHz samples of a 500 Hz tone (48-byte packets every 3 ms) with
  zero loss in the capture window, plus 16 kHz mSBC voice-recognition captures
  ([bluetooth-voice-recognition.md](bluetooth-voice-recognition.md)).

Physical Classic keyboards, gamepads, speakers, and headsets remain open for
hardware interoperability qualification.

[Bluetooth baseband](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-54/out/en/br-edr-controller/baseband-specification.html)
