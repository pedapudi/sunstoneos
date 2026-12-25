# A2DP signaling and SBC media transport

The Audio/Video Distribution Transport Protocol (AVDTP) worker in
[drivers/bluetooth/bt_avdtp.c](../drivers/bluetooth/bt_avdtp.c) (interface in
[include/bt_avdtp.h](../include/bt_avdtp.h)) sends or receives Subband Codec
(SBC) audio for the Advanced Audio Distribution Profile (A2DP) over Logical
Link Control and Adaptation Protocol (L2CAP) channels. In the integrated OS,
[apps/os/bluetooth-classic-audio.c](../apps/os/bluetooth-classic-audio.c) runs
both source and sink roles on the radio owner task with a 6 s AVDTP response
timeout. Board runs qualify both source and sink transfers against emulated
BlueZ peers, while physical A2DP speaker and phone interoperability remain
open ([radio status](status/radio.md)).

## The source negotiates SBC and sends frames

Call `bt_avdtp_init_source` with a four-byte SBC capability mask describing
formats the application can encode, then call `bt_avdtp_connect` on an
authenticated Classic Asynchronous Connection-Less (ACL) link (optionally fixing
a four-byte target endpoint validated by `bt_avdtp_sbc_endpoint_valid`). The source discovers remote stream
endpoints, inspects unoccupied audio sinks, and reads capabilities until one
matches. For each SBC field, the source picks the lowest set compatible bit
(with all standard formats offered, selecting 48 kHz, joint stereo, 16 blocks,
8 subbands, and loudness allocation) and intersects both endpoints' bitpool
ranges.

The source configures and opens the stream, opens a second L2CAP channel on
Protocol/Service Multiplexer (PSM) `0x0019` for media, and begins streaming
after the peer accepts `START`. Every control reply must match the active
signal and transaction label. Callers supply packets prefixed by
`BT_AVDTP_SBC_HEADER` (13 bytes reserved for the 12-byte Real-Time Transport
Protocol, RTP, header and 1-byte SBC media payload header) followed by 1 to 15
whole SBC frames. `bt_avdtp_send` validates format, frame count, and the peer's
negotiated media Maximum Transmission Unit (`bt_avdtp_media_mtu`), populates
the RTP and SBC headers,
advances the RTP timestamp by decoded samples per channel, and hands the packet
to L2CAP. Calling `bt_avdtp_close` on a streaming source sends `CLOSE` and
waits for the peer's reply before disconnecting channels.

Shared owners call `bt_avdtp_pump` after stepping L2CAP, standalone callers use
`bt_avdtp_step`, and `bt_avdtp_deadline` reports the next active timer. Source
signalling adapts Zephyr v4.2.1 AVDTP under Apache-2.0
([source pins](../sources.lock.json)).

## One SBC sink endpoint accepts a source's commands

The sink exposes one Stream Endpoint Identifier (`BT_AVDTP_SEID = 1`) for audio
SBC and acts strictly as an AVDTP acceptor, replying to peer commands without
initiating stream control commands. Initialize it either with caller-owned
`struct bt_avdtp_media` slots (`bt_avdtp_init`) or with a direct receive
callback (`bt_avdtp_init_receiver`, used by
[apps/os/bluetooth-classic-audio.c](../apps/os/bluetooth-classic-audio.c) to
copy verified SBC frames directly into the Classic event ring).

The supplied four-byte SBC capability element must include every A2DP 1.3
mandatory sink value, namely 44.1 and 48 kHz, all four channel modes, all four
block lengths, 4 and 8 subbands, both allocation methods, and a bitpool range
satisfying `2 <= min <= max <= 250` (16 and 32 kHz are optional).

The sink handles the following AVDTP signals.

- **`DISCOVER`.** Reports SEID 1 and whether it is currently in use.
- **`GET_CAPABILITIES` and `GET_ALL_CAPABILITIES`.** Return media transport and
  the SBC capability element without advertising delay reporting.
- **`SET_CONFIGURATION`.** Accepts media transport plus one SBC configuration
  where every field chooses one supported bit and the bitpool fits the
  advertised range. Refusals name the failing service category and AVDTP or
  A2DP error code (such as `INVALID_SAMPLING_FREQUENCY` for multiple rates).
  Content protection, delay reporting, and other optional categories return
  `UNSUPPORTED_CONFIGURATION`.
- **`GET_CONFIGURATION`.** Returns the active configuration.
- **`OPEN`, `START`, `SUSPEND`, `CLOSE`, and `ABORT`.** Follow the AVDTP stream
  state machine (idle, configured, open, streaming, closing, aborting),
  returning `BAD_STATE` for out-of-state commands, naming the first failing
  endpoint on `START` or `SUSPEND` refusal, and sending no reply to `ABORT` for
  an unknown endpoint.
- **`RECONFIGURE`, `SECURITY_CONTROL`, and unknown signals.** Always refused
  (with general reject for unsupported signals such as `DELAYREPORT`).

Signalling messages must arrive in single L2CAP packets. Because every
supported message fits the mandatory minimum L2CAP MTU, a fragmented signalling
packet faults the sink and retains its receive record. Responses arriving from
a peer are discarded because the sink sends no commands.

## Two L2CAP channels carry signaling and media

Install `bt_avdtp_admit` beneath the L2CAP authorization callback (chained like
`bt_sdp_server_admit`). For a sink, incoming PSM `0x0019` requires the security
policy to return `1` on that link. The first channel becomes the signalling
channel and pins the link, and a second channel on the same link becomes the
media channel only after `OPEN` has been accepted. For a source, outgoing PSM
`0x0019` is admitted for the registered source. Admission reserves the exact
next L2CAP channel generation so channels are never matched by reusable wire
Channel Identifiers (CIDs).

On every step while holding a channel outside local close, the worker rechecks
the security policy for PSM `0x0019` on that link. Any non-success result (for
example encryption loss or key revocation) faults the worker with
`BT_AVDTP_SECURITY`, halts commands and media publication, and retains channels
and unread records. A sink fault refuses only PSM `0x0019` and keeps delegating
other PSMs (such as Service Discovery Protocol, SDP, and Radio Frequency
Communication, RFCOMM) to the underlying policy.

One serialized task owns AVDTP and all lower workers. Each step handles at most
one signalling command and one media packet. Only one response may be in flight
at a time, bounded by `response_us` (1 µs to 60 s), while L2CAP keeps its
independent Extended Response Timeout (`ERTX`) bound for accepted bytes.

## Media is copied only when every SBC frame matches

While streaming, the sink parses each media packet as RTP, skipping
contributing source (CSRC) entries and header extensions, stripping RTP
padding, and reading the A2DP media payload header. Fragmented SBC frames are rejected. Every SBC frame
header must match the sync byte and the negotiated rate, block length, channel
mode, allocation method, subband count, and bitpool bounds, and computed frame
lengths (A2DP 1.3 §12.9) must cover the exact payload length.

Valid packets either pass directly to the `receive` callback
(`bt_avdtp_init_receiver`) or copy into a caller-provided `bt_avdtp_media` slot
with RTP sequence number, timestamp, frame count, L2CAP serial, and `gap`
(counting lost, invalid, or dropped packets since the previous published
packet). Read slots with `bt_avdtp_media` and release them with
`bt_avdtp_release_media`. Invalid packets, packets arriving outside streaming,
and packets arriving when slots are full are counted and discarded while
releasing the L2CAP receive buffer promptly so media cannot starve the shared
L2CAP pool.

## Closure releases channels only after confirmation

When a source sends `CLOSE` or `ABORT` and disconnects the media channel,
confirmed media closure returns the sink to idle while keeping signalling open
for a subsequent stream (in the OS owner, `SS_CLASSIC_AUDIO_CONFIG` is
published again before the next stream's data). If the source closes the
signalling channel, the sink closes any media channel, releases both, and
becomes ready for a new peer. `bt_avdtp_close` performs a bounded local
shutdown, closing media then signalling and retaining faults on expiry or
quarantined channels.

## Validation composes the actual lower stack and pinned SBC codec

[checks/bt-avdtp.py](../checks/bt-avdtp.py) and
[checks/bt-avdtp.c](../checks/bt-avdtp.c) run `bt_avdtp.c` with the real
Universal Asynchronous Receiver-Transmitter (UART), H4, Host Controller
Interface (HCI), ACL, L2CAP, and SDP server workers under AddressSanitizer and
UndefinedBehaviorSanitizer.

- SDP discovery of the A2DP sink record through the composed stack.
- Source endpoint selection, MTU enforcement, two decodable media packets, and
  confirmed stream closure.
- `DISCOVER`, capabilities, 21 configuration refusals, in-use endpoint, and the
  full open, start, suspend, close, and abort state machine.
- SBC media encoded with the pinned BlueZ `libsbc` (`drivers/bluetooth/msbc-source.json`),
  covering copied frames, RTP sequence gaps, decoded sine recovery above 25 dB
  signal-to-noise ratio, invalid packets, slot exhaustion, and frame-length
  agreement across 128 parameter combinations.
- Peer signalling closure, local closure, security revocation during streaming
  (retaining both channels and records), fragmented signalling fault isolation
  (keeping SDP usable), response expiry, and freestanding AArch64 compilation.

AVDTP 1.3 and A2DP 1.3 signal codes are encoded from the specifications (which
are not yet pinned as cached files in the external source cache).

## The BlueZ peer exercises both streaming roles

Case 5 of [apps/bluetooth-check](../apps/bluetooth-check/) runs A2DP source and
sink on the board against [tools/bluetooth_audio_peer.py](../tools/bluetooth_audio_peer.py)
using the [BlueZ Media API](https://github.com/bluez/bluez/blob/5.85/doc/org.bluez.Media.rst)
(checked locally by [tools/test-bluetooth-audio-peer.py](../tools/test-bluetooth-audio-peer.py)).
Both directions transferred and verified four 48 kHz joint-stereo SBC frames
(332 compressed bytes) over encrypted AVDTP in board runs
([docs/evidence/radio.jsonl](evidence/radio.jsonl)).

## Remaining work

- Content protection, delay reporting, and fragmented signalling.
- Cached reference copies of the AVDTP 1.3 and A2DP 1.3 specifications.
- Physical interoperability testing with real A2DP sources and sinks.
