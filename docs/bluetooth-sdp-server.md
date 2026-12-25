# Local Bluetooth service discovery for Classic profiles

The native Service Discovery Protocol (SDP) server in
[drivers/bluetooth/bt_sdp_server.c](../drivers/bluetooth/bt_sdp_server.c)
(interface in [include/bt_sdp_server.h](../include/bt_sdp_server.h)) publishes
immutable Classic Bluetooth service records to connected peers over incoming
Logical Link Control and Adaptation Protocol (L2CAP) Protocol/Service
Multiplexer (PSM) 1 channels. It answers `ServiceSearch`, `ServiceAttribute`,
and `ServiceSearchAttribute` requests for a configured Hands-Free Profile (HFP)
Audio Gateway (AG) plus optional Advanced Audio Distribution Profile (A2DP)
sink (`bt_sdp_server_init`), or for a standalone Classic audio profile set
covering A2DP sink, A2DP source, Audio/Video Remote Control Profile (AVRCP)
target, and AVRCP controller (`bt_sdp_server_init_audio`). Publishing an SDP
record advertises parameters only and grants no pairing, profile compliance, or
audio authorization.

## Records describe an explicitly admitted profile

Every server database includes the SDP server record at handle `0x00000000`
(advertising SDP version 1.0) plus caller-selected immutable service records at
distinct handles of at least `0x10000` (handle `0` omits a record).

- **HFP Audio Gateway record (`bt_sdp_server_init`, `struct bt_sdp_ag_profile`).**
  Publishes service classes Hands-Free Audio Gateway (`0x111f`) and Generic
  Audio (`0x1203`), L2CAP and Radio Frequency Communication (RFCOMM) protocol
  descriptors with the chosen RFCOMM server channel, Public Browse Group
  membership, Hands-Free profile universally unique identifier (UUID) `0x111e`
  with caller-supplied HFP 1.9 version, `Network` capability
  (equal to `AT+BRSF` feature bit 5), and `SupportedFeatures` (bits 0 through 4
  matching `AT+BRSF` bits 0 through 4, and bit 5 wideband speech matching
  `AT+BRSF` bit 9 codec negotiation). Admission rejects unsupported higher
  feature bits, super-wideband speech, and enhanced voice recognition. The
  caller must own the advertised RFCOMM channel and implement the advertised
  AG capabilities ([bluetooth-hfp.md](bluetooth-hfp.md)).
- **Optional A2DP sink record (`sink_handle` in `struct bt_sdp_ag_profile`).**
  Publishes service class Audio Sink (`0x110b`), L2CAP PSM `0x0019` with
  Audio/Video Distribution Transport Protocol (AVDTP) 1.3, Public Browse Group,
  A2DP 1.3 (`0x110d`), and nonzero `SupportedFeatures` bits (headphone `1`,
  speaker `2`, recorder `4`, amplifier `8`). The caller must run an
  [AVDTP sink](bluetooth-a2dp.md) on PSM `0x0019` for every admitted link.
- **Audio-only profile database (`bt_sdp_server_init_audio`, `struct
  bt_sdp_audio_profile`).** Publishes any subset of A2DP sink (`sink_handle`),
  A2DP source (`source_handle`), AVRCP target (`target_handle`), and AVRCP
  controller (`controller_handle`) records at distinct handles of at least
  `0x10000`.

## Admission reserves only incoming SDP channel generations

Initialize a zero-filled `struct bt_sdp_server` with caller-supplied
`struct bt_sdp_server_session` storage (`sessions`, `session_count`) before
L2CAP starts, or on an active L2CAP worker holding no channel before incoming
links are admitted. Install `bt_sdp_server_admit` beneath the RFCOMM registry's
`authorize_psm` callback (using an aggregate context wrapper when chaining both
callbacks).

Unrelated PSMs and outbound SDP calls delegate unchanged to the caller's
`policy` callback. Incoming PSM 1 requires `policy` returning `1`, an active
non-flushed Asynchronous Connection-Less (ACL) generation, free session
capacity, and no existing server session on that link. Admission records the
exact next L2CAP channel generation and adopts only that matching generation,
link, and PSM.

One serialized task owns the server and lower workers. Call `bt_sdp_server_step`
to step the full lower stack or `bt_sdp_server_pump` when the shared Classic
owner ([apps/os/bluetooth-classic.c](../apps/os/bluetooth-classic.c)) already
stepped L2CAP. `bt_sdp_server_deadline` returns the earliest active session
timeout for event-driven waits.

## Requests and continuations have fixed bounds

Request headers and data elements use big-endian SDP encoding. Search patterns
accept up to 12 UUIDs in 16-bit, 32-bit, or Bluetooth-base 128-bit form,
requiring every UUID in the pattern to appear in a matching record. Attribute
ID lists accept up to 64 ordered, nonoverlapping IDs or ranges and return
selected attributes in ascending ID order.

Malformed requests with a complete header receive standard SDP `ErrorResponse`
Protocol Data Units (PDUs) distinguishing unknown handles, invalid syntax,
inconsistent PDU lengths, and invalid continuation states. A request too short
to supply a transaction ID marks that session with `BT_SDP_SERVER_SHORT` and
retains the raw bytes without disrupting other sessions.

Replies obey the smaller of the peer's negotiated L2CAP Maximum Transmission
Unit (MTU) and the requested maximum byte count, splitting encoded attribute
bytes at any offset while keeping complete sequence headers accurate. All configured records assemble
within `BT_SDP_SERVER_RECORD_BYTES` (366 bytes) inside static session buffers
with zero heap allocation.

A 12-byte continuation token encodes an opaque query ID and byte offset without
exposing pointers. The server retains the original request parameters and
verifies an exact match (ignoring transaction ID and continuation) on the same
channel generation, at the expected offset, before `query_deadline`. Each new
query allocates a fresh query ID, and identity exhaustion refuses further
queries. At most one response per session awaits controller credit retirement
at a time so remote peers cannot force unbounded memory growth.

## Deadlines preserve lower ownership

Callers supply `response_us` (per-request bound including controller credit
retirement) and `query_us` (total bound across continuations, with
`query_us >= response_us`). Accepted L2CAP transmissions keep their independent
Extended Response Timeout (`ERTX`) transport bound so partial Universal
Asynchronous Receiver-Transmitter (UART) frames finish cleanly after caller
expiry.

`bt_sdp_server_close` halts new responses under an independent close deadline,
waits for any accepted response to retire its credits, and then disconnects the
L2CAP channel. `bt_sdp_server_release_channel` frees the session only after
confirmed L2CAP closure and release of all lower receive and transmit leases.
Lower faults pin uncertain resources for external teardown.

## Validation uses the actual lower software stack

The host model drives incoming PSM 1 admission through the real RFCOMM registry
and UART, H4, Host Controller Interface (HCI), ACL, and L2CAP workers under
AddressSanitizer and UndefinedBehaviorSanitizer, verifying encoded AG and audio records, UUID forms,
attribute ranges, MTU segmentation, malformed requests, continuation replay,
query expiry, credit backpressure, short-request retention, channel release,
and freestanding AArch64 compilation. Archived outputs live under
`~/.cache/sunstoneos/evidence/bluetooth-sdp-server-20261016/model2/`.

Primary specifications are
[Bluetooth Core 5.4, Volume 3, Part B](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-54/out/en/host/service-discovery-protocol--sdp--specification.html)
sections 3 through 5 and
[Hands-Free Profile 1.9](https://www.bluetooth.org/DocMan/handlers/DownloadDoc.ashx?doc_id=574215)
section 6.3 and Tables 6.5 through 6.6 (SHA-256
`56f5fcce59cc4342c38d13ed44cc87b28ce73d1f2214dc909d121c378575fa41`), with wire
constants checked against
[BlueZ `lib/sdp.h`](https://github.com/bluez/bluez/blob/0845b8f6ef2ac004b1c953cf4fe4ca3458cd8e36/lib/sdp.h).
In the integrated OS, `bt_sdp_server.c` serves A2DP, AVRCP, and HFP Audio
Gateway records on the board against emulated peers
([radio status](status/radio.md)), while physical headset interoperability
remains open.
