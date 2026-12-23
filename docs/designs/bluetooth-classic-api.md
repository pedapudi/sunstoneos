# Classic Bluetooth application profiles

The radio owner supports an outgoing Classic Bluetooth connection on UART1.
An application declares Classic HID, Serial Port Profile (SPP), A2DP audio,
AVRCP media control or Hands-Free Profile (HFP) audio capture in
[the Classic Bluetooth SDK](../../include/sunstone_classic.h). The declaration
gives the owner its ACL link, L2CAP channel and link-key counts. The owner
allocates those records from the unified memory ledger. The application
declares and supplies the shared event and payload storage it can consume.

The Bluetooth service starts at the application's first Bluetooth call
(`apps/os/bluetooth.c`). The application chooses Classic or LE. The radio
owner's one H4 connection serves
the selected host. The Classic security worker binds one peer at a time.
`ss_classic_disconnect` of an HFP gateway releases its peer: the connection
ends, the key is erased and page scan stops, and after the final
`DISCONNECTED` the application may connect or discover another peer. The other
profiles serve one peer until the radio restarts. The separate audio-headset service was retired on
2026-12-13: a headset is a Hands-Free peer of this interface's HFP gateway
(`ss_classic_peer.hfp_features`, [HFP](../bluetooth-hfp.md)).

## Connecting and reading input

Call `ss_classic_discover` from the application task to run a General Inquiry.
The request specifies a duration in 1.28 s periods and can filter by service
UUID, Class of Device or both. With both filters present, either match
suffices unless the application sets `SS_CLASSIC_FILTER_ALL`.

Each `SS_CLASSIC_DISCOVERED` event carries a `ss_classic_discovered` header
followed by the UTF-8 name when available. The header identifies the peer by
address and includes its paging parameters, Class of Device and any signal
measurement. If a later report supplies a name, a UUID match or a stronger
signal, the owner publishes an updated report for that address. Applications
can use `SS_CLASSIC_DISCOVERED_BYTES` to reserve room for the longest
Bluetooth name.

With `SS_CLASSIC_DISCOVER_RESOLVE_NAMES`, the radio owner queries peers
without complete names after `Inquiry Complete`. It queries UUID matches
first and uses the signal strength to order candidates in each group. If a
name query fails or the remaining time is too short for another query, the
application keeps the names already reported. The search ends with
`SS_CLASSIC_DISCOVERY_DONE`. To select a device while a search is running,
call `ss_classic_disconnect`, wait for that event and use
`ss_classic_connect` with the chosen peer's paging parameters.

`ss_classic_connect_discovered` searches for the requested UUID and
automatically connects the strongest matching peer within one time budget.
Its inquiry reports stay inside the owner. Inquiry with no match ends with
`SS_CLASSIC_DISCONNECTED` and status `SS_CLASSIC_INQUIRY_UNMATCHED`.

Pass existing link keys to restore encryption. With
`restore_only`, the SDK publishes profile events only after the controller
authenticated and encrypted the link using a restored key. The encryption event
carries the key provenance. Fresh pairing publishes a bond event with the link
key for the application to save through
[the bond file API](../../include/sunstone_bonds.h).

If the controller reports a pairing or authentication failure, the owner
closes the ACL connection and publishes `SS_CLASSIC_DISCONNECTED` with the
HCI status. A page failure has the same event status and no ACL handle to
close. After an ACL attempt the event carries the observed pairing stages,
the local and remote I/O and authentication requirements, and the controller's
pairing and authentication statuses. The payload uses
`ss_classic_pairing_trace` and contains no address, passkey or key material.
If the time budget expires after the controller accepts Authentication
Requested, the owner disconnects the live ACL handle and reports
`SS_CLASSIC_OPERATION_TIMEOUT`. A pairing event that arrives during this
close may update the trace without admitting new security commands.

The radio task advances HCI, ACL and L2CAP once before it advances the
selected profile. Fresh pairing during service setup uses General Bonding
under Bluetooth Core 5.4 Vol. 3 Part C §6.5.3.1. Authentication and encryption precede the
profile's service discovery. The HID host opens the control channel followed
by the interrupt channel by default. To let the device initiate those
channels, set `accept_hid_channels` in the peer policy and declare three
L2CAP channels so SDP can run while HID channels open. On that path the owner
accepts the standard control and interrupt PSMs from the selected encrypted
ACL and requires control first. In both modes the descriptor event precedes
the connected event and any report. HID input carries the report bytes and
the report ID when the descriptor defines one. The SPP client discovers the
server channel through SDP and exchanges data over RFCOMM. A confirmed
RFCOMM opening refusal closes the L2CAP channel and ACL link, then reports
`SS_CLASSIC_PROFILE_REFUSED`.

Assign one task to consume Classic events. The main task or a worker can
call `ss_classic_event_wait_until` with an absolute microsecond deadline
to sleep while the queue is empty. The main task also receives the usual
wake hint on each enqueue.

Borrow an event with `ss_classic_event` and release it with
`ss_classic_event_release`. An application can copy the data before release
if it needs to retain a report. Releasing a bond event clears its key from
the queue. The application submits a HID output report or an SPP frame with
`ss_classic_send`, sizing frames to the negotiated maximum returned by
`ss_classic_tx_mtu()` once `SS_CLASSIC_CONNECTED` arrives. For SPP, the
application declares its outbound frame window in `transmit_slots` (defaulting
to `events` in `SS_BLUETOOTH_CLASSIC_PROFILES`, or set independently with
`SS_BLUETOOTH_CLASSIC_PROFILES_TX`). The owner bounds that window by the
controller's reported Classic ACL buffer count (and `BT_ACL_TX_SLOTS`),
allocates the RFCOMM transmit slots and matching L2CAP transmit PDU storage
from the shared ledger, and accepts the next `ss_classic_send` frame as soon
as the previous frame enters an RFCOMM transmit slot. The owner publishes
`SS_CLASSIC_TRANSMITTED` in order as the controller retires each frame via
HCI `Number Of Completed Packets`. Disconnect waits for channel and ACL
retirement.

The HID adaptation uses ESP-IDF v5.5.1 Bluedroid's HIDP dispatch and connection
order. The assigned channels and their connection order follow HID Profile
1.1.1 §5.2.2. The SPP adaptation uses Bluedroid's SDP endpoint selection. The original
copyright notices and source pins are in [NOTICE](../../NOTICE) and
[sources.lock.json](../../sources.lock.json).

## Audio and media controls

The A2DP source and sink negotiate the Subband Codec (SBC) configuration over
the Audio/Video Distribution Transport Protocol (AVDTP). The SDK delivers the
four SBC information bytes in `SS_CLASSIC_AUDIO_CONFIG` before data on each
stream, including when the peer keeps the signaling channel open between streams.
For a source, the event status and `ss_classic_tx_mtu()` give the smaller of
the declared payload size and the peer’s limit after the audio headers.
Submit whole SBC frames within that limit. A nonzero `SS_CLASSIC_TRANSMITTED`
status reports a failed send, including a queued packet lost on stream closure.
A sink receives whole frames
with the frame count and the number of missing RTP packets before the event.
If the sink's peer disconnects during setup or streaming, the owner retires
the closed channels and publishes the HCI reason. If the opening time budget
expires with the link still up, it closes the link and reports
`SS_CLASSIC_OPERATION_TIMEOUT`.

The audio declaration can include AVRCP. It then accepts media controls on the
same authenticated connection. The standalone AVRCP profile also sends a two
byte operation and press or release value. The completion event carries the
peer's response.

## Hands-Free audio capture over the radio owner

The Hands-Free Profile audio gateway receives a headset microphone stream.
The application declares its synchronous link capacity with
`SS_BLUETOOTH_CLASSIC_SYNC_PROFILES` and selects `SS_CLASSIC_HFP_AG`.
The radio owner checks that the HCI command list and buffer limits support
synchronous audio. Before connecting, it sets the event mask, reads the
controller's connection-accept timeout, and enables and reads back
synchronous flow control and erroneous-data reporting. The owner leaves
page scan disabled because this profile uses an outgoing ACL connection.
The radio owner serves Bluetooth after its Wi-Fi pass, so a UART interrupt can
wait for a whole pass. During an upload, a pass takes longer than the 410 µs
that half the FIFO needs to fill at 3.125 Mbaud. A late service loses no bytes:
UART1 runs with automatic RTS/CTS, which holds the controller while the FIFO is
above its half trigger (A733 manual 18.10.9.9), and an overrun would still
fault as a line error. The bound on interrupt-to-service is the radio service's
1 s supervision window (`apps/os/os-services.h`). The owner checks each
interrupt against it, from delivery to the rearm after the drain. Admission of
an incoming request uses that window plus four half-FIFO trigger times as the
receive latency, so the 2 s response timeout plus about 1 s must stay under the
controller's accept timeout (5 s by default).

A failure in the Hands-Free stack closes the port as any other failure does.
The owner de-asserts RTS so that a controller still sending audio stops, waits
for the line to go quiet, then flushes, drains and resets UART1. The radio's
power-off ends the controller's links. The application sees the failure in
its Bluetooth status. For a fault in the synchronous worker, the failure word
names the SCO error, link phase, ACL state and, for an identity fault, which
check failed.

After the ACL is encrypted, the owner discovers the Hands-Free service and
opens its RFCOMM channel. Callers can select a specific advertised channel
when a peer publishes several Hands-Free records. The headset and gateway
complete the HFP 1.9 service-level exchange over that channel. The gateway then starts a
synchronous link for narrowband CVSD audio. The SDK reports connected
after the synchronous link opens, then supplies signed 16-bit
little-endian samples at 8 kHz with the controller's packet status. The
gateway retains the authenticated RFCOMM channel until the synchronous
link and its packets retire. It then closes RFCOMM, L2CAP and ACL.
[HFP control](../bluetooth-hfp.md) and [audio transport](../bluetooth-audio.md)
describe the protocol workers.

## Qualification

The Classic HID and SPP case of `bluetooth-check` uses the radio and Classic
profile services. Its input carries the service UUID,
profile and inquiry duration. The application connects the strongest
matching responder with `ss_classic_connect_discovered`. HID fixture profile `0x81` selects
device-initiated channels. Its result counts encryption, pairing,
reports, serial bytes and disconnect events. The source-level host check
exercises SDP record validation, HID channel and report handling, transmission
and close, selection of an RFCOMM server channel, and Classic inquiry
filtering, EIR name parsing, Remote Name Request resolution, deduplication and
early cancellation.

The SPP fixture can measure an ordered receive stream from BlueZ (a 4-byte
second input holding the receive byte count) or an ordered transmit stream to
BlueZ (an 8-byte second input holding zero and the transmit byte count), along
with the HCI and ACL dispatch costs on core 0. It declares
`SS_CLASSIC_SPP_FRAME_MAX` payload bytes and checks the transferred content.
SPP derives its receive MTU from the application's payload declaration,
the L2CAP PDU store, the controller's reported ACL limit and the installed
H4 record capacity (`SS_CLASSIC_L2CAP_MTU_MAX + 4` bytes). SPP allocates its
RFCOMM receive slots once from the application's declared event count. The
event ring holds delivered data while the private receive slots back credits
and retain frames if the ring fills. For windows larger than four slots, RFCOMM
publishes the full initial window right after PN negotiation, then coalesces
credit-grant UIH frames in batches of one quarter of the window while keeping
at least half the window in flight at the peer. The Classic HID and SPP case
declares 32 receive slots (~32 KiB, coalescing grants into 8-credit UIH frames).
SDP, HID and audio use their own channel limits.
The peer submits bulk socket writes and Linux forms RFCOMM frames at the
negotiated maximum. The fixture reports that maximum, both L2CAP MTUs,
controller transmit buffer limits, receive-credit availability, and UART
byte counts. The peer receipt records how much send memory was available
while it queued the stream. The board-qualified path uses fresh Just Works
pairing, verified encrypted transport, and a scoped service authorization
on the host. The fixture can bind the Classic peer in memory using a
preceding randomized LE exchange.

The AIC reports a 1,021-byte Classic ACL buffer and nine transmit credits.
Those credits control traffic from SunstoneOS to the controller.
The receive direction relies on UART RTS and CTS. The controller refuses
HCI Host Buffer Size with status 0x11, so it receives no HCI credit grant
from the host. The fixture computes the UART serialization time from
the transmitted or received byte count and ten wire bits per byte.
Its RFCOMM credit timing ends when the UART accepts the grant, before
the remote sender receives it.

A full 667-byte RFCOMM frame uses 676 ACL payload bytes including the Basic
L2CAP header. It fits in a 679-byte 2-DH5 packet. A full 1,012-byte frame
requires 1,021 ACL payload bytes, fitting one 3-DH5 packet or multiple
smaller packets. The board-qualified SPP configuration delivered 201,021
payload bytes per second over a 512 KiB encrypted receive stream at
3.125 Mbaud with 1,012-byte frames and eight declared receive slots.
The HCI counters do not record the packet types used over the air.
[Core 5.4 Volume 2 Part B Table 6.8](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-54/out/en/br-edr-controller/baseband-specification.html)
[Radio evidence](../evidence/radio.jsonl)

The Classic audio case uses the same inquiry input. For
A2DP it also takes four SBC configuration bytes followed by complete frames.
It checks the negotiated format and the frames transmitted or received. For
AVRCP it requires successful peer responses to play press and release.
The HFP case takes the inquiry UUID, inquiry
duration and RFCOMM channel. Its BlueZ peer uses a free channel assigned by
Linux and verifies that BlueZ publishes the corresponding SDP record before
writing the fixture input. The application checks 512 contiguous samples
against the 500 Hz tone and reports correlation, packet loss and disconnect
status.
The AVRCP controller is board-qualified with an emulated player. The run
received accepted press and release responses and the peer recorded one Play
call. With the emulated Classic HID device, the board verified a 94-byte
descriptor and received both a keyboard report and a gamepad report on
device-initiated channels. Both A2DP directions transferred four SBC frames
totaling 332 compressed bytes. For sink qualification, BlueZ paired the
peer and the source fixture sent AVDTP signaling and media directly over two
encrypted L2CAP channels. The fixture began configuration after holding
signaling open for 30 seconds. BlueZ's Media API supplied the emulated sink
for source qualification. The HFP gateway captured 512 contiguous samples
of the 500 Hz tone after the four control exchanges. The peer sends signed
16-bit PCM in 48-byte packets every 3 ms. [Board records](../evidence/radio.jsonl)
