# Native Bluetooth SDP service discovery

The Service Discovery Protocol (SDP) client in
[drivers/bluetooth/bt_sdp.c](../drivers/bluetooth/bt_sdp.c) (public interface in
[include/bt_sdp.h](../include/bt_sdp.h)) queries advertised Classic service
records on a connected peer. It opens a dedicated Protocol/Service Multiplexer
(PSM) 1 channel through the [native L2CAP worker](bluetooth-l2cap.md) and sends
`ServiceSearchAttribute` requests for a caller-selected 16-bit service
universally unique identifier (UUID), retrieving all attributes of every
matching record. Classic profile setups (Human Interface Device, HID, Serial Port Profile, SPP,
Advanced Audio Distribution Profile, A2DP, Audio/Video Remote Control Profile,
AVRCP, and Hands-Free Profile, HFP) use this client to learn remote channels
and descriptors. Advertised SDP records describe capabilities only and never
grant authentication or authorization.

## One task owns the query and its lower transport

`bt_sdp_begin` binds a zero-initialized `struct bt_sdp` client to an active
Logical Link Control and Adaptation Protocol (L2CAP) worker and an established
Asynchronous Connection-Less (ACL) link generation. The L2CAP admission policy
must authorize PSM 1 on that link's current security state, and the client must
be disjoint from all lower worker structs and H4 receive buffers.

The owning task drives progress through `bt_sdp_step` (which steps the full
Universal Asynchronous Receiver-Transmitter, UART, H4, Host Controller
Interface, HCI, ACL, and L2CAP stack) or `bt_sdp_pump` (used by
[apps/os/bluetooth-classic.c](../apps/os/bluetooth-classic.c) after the shared
Classic owner steps L2CAP once). Each pass handles at most one SDP response
while leaving other L2CAP channels and unrelated HCI records untouched for
their own consumers.

Each query owns one opaque L2CAP channel generation and releases its copied
L2CAP transmit record only when L2CAP reports controller credit retirement.

## Continuations preserve the request and its transaction identity

SDP uses big-endian byte order. Every request receives a fresh transaction ID
starting at 1, with at most one request in flight. The client accepts a reply
only on its owned channel, with the matching transaction ID, after the complete
request entered UART and the reply's first ACL fragment was acquired afterward.
Stale replies from earlier transactions cannot append bytes or complete the
query.

When a peer's response exceeds one L2CAP Maximum Transmission Unit (MTU), the
peer returns an opaque continuation token of up to 16 bytes. The client copies that token into the
next request (keeping the same search UUID and attribute range with a new
transaction ID) up to `BT_SDP_SEGMENTS` (16) segments so a misbehaving server
cannot loop forever.

Response fragments may split SDP data-element headers or values across segment
boundaries. The client reassembles all attribute bytes into `bytes[BT_SDP_BYTES]`
first, then validates the full structure. Its advertised `MaximumAttributeByteCount`
reserves room for the SDP header, byte count, and 16-byte continuation state
within the channel's negotiated receive MTU, and every response must have
consistent Protocol Data Unit (PDU) length, byte count, and continuation length.

## Parsed records retain complete attribute values

The parser validates data-element types, size encodings, nested lengths, and
depth bounds. Attribute IDs within each record must appear in strictly
ascending order, every record must contain a unique `ServiceRecordHandle` and a
`ServiceClassIDList`, and traversal cannot exceed `BT_SDP_ELEMENTS` (512)
elements.

Once the query reaches `BT_SDP_COMPLETE`, `bt_sdp_record(client, index)` returns
a read-only `struct bt_sdp_record` view with its handle, attribute slice,
explicit `matches_class` flag (comparing 16-bit, 32-bit, and Bluetooth-base
128-bit UUIDs), and parsed protocol endpoints. `bt_sdp_attribute(client,
record, id)` returns the attribute's offset and length inside `client->bytes`,
including its data-element header, preserving unknown binary or text attributes
verbatim without adding NUL terminators.

Protocol descriptor parsing handles both single protocol stacks and alternative
lists. A stack starting with L2CAP followed by Radio Frequency Communication (RFCOMM)
populates `struct bt_sdp_endpoint` with the advertised RFCOMM server channel
byte and optional L2CAP PSM (`0` when omitted). Upper owners (`bt_rfcomm`, `bt_hid_host`,
`bt_a2dp`, `bt_hfp`) then validate profile-specific attributes, versions,
channel ranges, and link security before connecting.

## Query expiry does not release transport ownership

The caller provides one absolute microsecond deadline covering L2CAP setup and
all continuation exchanges. Expiry sets `status = BT_SDP_EXPIRED`, blocks
result publication, and stops further requests without automatic retries.
Remote `ErrorResponse` codes populate `remote_error` (`BT_SDP_REMOTE_ERROR`),
distinct from storage overflow (`BT_SDP_LIMIT`) and malformed syntax
(`BT_SDP_INVALID`).

Because an accepted L2CAP transmit packet carries an independent Extended
Response Timeout (`ERTX`) lower transport bound, the worker may finish sending
an in-flight packet after query expiry to preserve UART framing and retire
controller credits without starting new continuations.

`bt_sdp_close` cancels an active query and requests L2CAP channel closure under
a separate close deadline, allowing held receive records (including malformed
replies retained for diagnosis) to be discarded. The client reaches
`BT_SDP_CLOSED` only after confirmed L2CAP closure and release of all lower
receive and transmit leases. Validated views from `BT_SDP_COMPLETE` stay
readable through `BT_SDP_CLOSED` until `bt_sdp_release` frees the client for
reuse.

## Fixed bounds make unsupported sizes explicit

| Resource | Bound |
| --- | --- |
| Query selection | One 16-bit service UUID, all attributes |
| Assembled attribute bytes | 4,096 (`BT_SDP_BYTES`) |
| Response segments | 16 (`BT_SDP_SEGMENTS`) |
| Service records | 8 (`BT_SDP_RECORDS`) |
| Attributes across all records | 64 (`BT_SDP_ATTRIBUTES`) |
| Data elements traversed | 512 (`BT_SDP_ELEMENTS`) |
| Parser traversal depth | 8 levels including outer buffer (`BT_SDP_DEPTH`) |
| Advertised RFCOMM alternatives | 4 per record (`BT_SDP_ENDPOINTS`) |
| Continuation value | 16 bytes (protocol maximum) |

Exceeding any storage bound transitions the query to `BT_SDP_LIMIT` while
keeping diagnostic state and transport ownership intact. Separate client
`ServiceSearch` and `ServiceAttribute` queries and arbitrary 128-bit client
search UUIDs remain unimplemented in `bt_sdp.c`. Local service publication is
handled by the separate [SDP server](bluetooth-sdp-server.md).

## Sources and focused validation

Protocol encoding follows
[Bluetooth Core 5.4, Volume 3, Part B](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-54/out/en/host/service-discovery-protocol--sdp--specification.html)
sections 3, 4.1 through 4.4, 4.7, and 5.1.
[BlueZ revision `0845b8f6ef2ac004b1c953cf4fe4ca3458cd8e36`](https://github.com/bluez/bluez/tree/0845b8f6ef2ac004b1c953cf4fe4ca3458cd8e36)
(`lib/sdp.h`) provides extracted wire constants for the host check with its
original notices preserved externally, while runtime code is original C.

The host model in [checks/bt-sdp.c](../checks/bt-sdp.c) and
[checks/bt-sdp.py](../checks/bt-sdp.py) tests the real UART, H4, HCI, ACL,
L2CAP, and SDP workers under AddressSanitizer and UndefinedBehaviorSanitizer
across split data elements, alternative stacks, retained results during credit
retirement, confirmed close, late replies, malformed payloads, and storage
bounds, archiving outputs and AArch64 objects under
`~/.cache/sunstoneos/evidence/bluetooth-sdp-20261016/model2/`. On the board,
`bt_sdp.c` runs inside the integrated OS for Classic HID, SPP, A2DP, AVRCP, and
emulated HFP fixtures ([radio status](status/radio.md)), while physical Classic
peripherals and headsets remain open for hardware qualification.
