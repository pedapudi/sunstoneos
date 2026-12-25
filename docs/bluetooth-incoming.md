# Incoming Bluetooth ACL connections

The Asynchronous Connection-Less (ACL) link worker in
[drivers/bluetooth/bt_acl.c](../drivers/bluetooth/bt_acl.c) accepts explicitly
reserved Bluetooth Classic (Basic Rate and Enhanced Data Rate, BR/EDR) peers
and rejects unreserved peers through standard Host Controller Interface (HCI)
commands. This layer handles baseband connection admission only. Pairing,
authenticated peer identity, and profile authorization belong to the security,
Logical Link Control and Adaptation Protocol (L2CAP), and Radio Frequency
Communication (RFCOMM) owners.

## Reserve a peer before its request arrives

One serialized task owns ACL, HCI, and Universal Asynchronous
Receiver-Transmitter (UART) state. After controller identification and
[incoming or audio controller configuration](bluetooth-config.md), calling
`bt_acl_incoming(acl, response_timeout_us)` enables incoming ACL handling once.
Admission requires the controller to advertise `Accept Connection Request` and
`Reject Connection Request`, idle command ownership, no earlier link attempts,
and a `response_timeout_us` that fits below the read-back Connection Accept
Timeout after subtracting authenticated receive latency. Requests preserved
across configured HCI handoff remain owned for classification.

`bt_acl_listen(acl, address, deadline, &link_generation)` copies a nonzero
6-byte peer address into a free `struct bt_acl_link` slot and returns its
reserved generation. `deadline` covers waiting for `Connection Request` and
completing the connection. The local controller address and any peer that is
already reserved, currently being rejected, or holding an unretired handle are
refused. If a peer's earlier attempt closed before the controller assigned a
handle, `bt_acl_listen` reuses that slot under a new generation. Until the
caller reserves the peer again, incoming pages from that peer receive no host
reply and expire under the controller's Connection Accept Timeout.

When an incoming ACL `Connection Request` (`0x04`) matches a reserved peer, the
worker copies the peer's Class of Device and record serial into the slot and
sends `Accept Connection Request` (`0x0409`) with role `1` (remain peripheral).
A matching `Command Status` acknowledges submission, and only a subsequent
successful `Connection Complete` (`0x03`) with matching address and unused
handle transitions the generation to `BT_ACL_CONNECTED`.

Because peer addresses and Class of Device bytes are unauthenticated on air,
reserving a peer permits baseband connection only. `Link Key Request` and other
security events remain owned for the Classic security worker, and
[L2CAP](bluetooth-l2cap.md) and [RFCOMM](bluetooth-rfcomm.md) enforce profile
security policy on the active link generation.

## Rejection holds a slot until its terminal event

An incoming ACL `Connection Request` from an unreserved peer claims a free link
slot and sends `Reject Connection Request` (`0x040a`) with reason `0x0e`
(rejected due to security reasons), or `0x0f` (unacceptable Bluetooth address)
if the request uses the local controller address. Both commands require
`Command Status` followed by a failed `Connection Complete`, which returns the
slot to `BT_ACL_UNUSED` because a rejected attempt never held a handle, packet,
or caller generation. An unexpected successful `Connection Complete` after a
rejection faults `bt_acl`.

If every link slot is occupied, or if incoming handling has not been enabled,
an unreserved request receives no host reply. `bt_acl` releases the H4 receive
slot so the controller's Connection Accept Timeout refuses the peer on air
(Core 5.4 Vol 4 Part E §7.3.14), and the resulting failed `Connection Complete`
is released. The same no-reply path applies when a peer's previous link ended
but has not yet been retired, when an earlier attempt closed without a fresh
`bt_acl_listen`, or when the local host is already paging that same peer
(collision status `0x10`).

A refused command closes the attempt while retaining its status. An
unknown-command error may arrive as `Command Complete`, while a successful
`Command Complete` can never substitute for `Command Status` or `Connection
Complete`. Incoming requests can proceed concurrently with outbound attempts
and active ACL data transfers while sharing the serialized HCI command slot.

To reconnect a peer after a closed link, the caller retires upper owners in
order (`bt_sco_retire`, `bt_security_detach`, and `bt_l2cap_retire_link`, which
calls `bt_acl_retire`) once all packets for that link are released, freeing the
slot and handle for a fresh generation.

A duplicate `Connection Request` from a peer currently being accepted or
rejected, an uncertain terminal event, a refused `Reject Connection Request`,
or a response timeout faults the worker and retains all slots and controller
ownership until external teardown resets UART1 and the controller. Valid
Synchronous Connection-Oriented (SCO) and Enhanced SCO (eSCO) connection
requests stay retained for the synchronous audio owner without consuming ACL
link slots.

## Controller configuration and pairing remain prerequisites

The [HCI configuration sequence](bluetooth-config.md) enables page scan, sets
the event mask, disables automatic acceptance, and reads back the controller's
Connection Accept Timeout. Incoming admission verifies that
`response_timeout_us + receive_latency_us < accept_timeout_slots * 625` using
the live scheduling authority callback.

The host response deadline starts when `bt_acl` classifies the `Connection
Request` and clips to the reserved peer's absolute deadline, bounding command
transmission through terminal `Connection Complete`. H4 record tags enforce
UART acquisition ordering so pre-existing status bytes cannot satisfy a newer
command.

## Validation uses the actual UART and link workers

The host model [checks/bt-acl-incoming.py](../checks/bt-acl-incoming.py)
drives the real UART, H4, HCI, and ACL workers against Linux `hci.h` wire
structures following Bluetooth Core 5.4 Vol 4 Part E §§7.1.8, 7.1.9, 7.7.3, and
7.7.4 ([official HCI
specification](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-54/out/en/host-controller-interface/host-controller-interface-functional-specification.html)).
It verifies accepted traffic and credit retirement, rejection and command
refusal, concurrent attempts, stale events, retained security and synchronous
requests, handle quarantine, exhaustion, deadlines, repeated rejections across
more peers than link slots, unanswered requests when all slots are busy, and
slot reuse after pre-handle closure under AddressSanitizer and
UndefinedBehaviorSanitizer, plus AArch64 compilation. Archived outputs sit
under `~/.cache/sunstoneos/evidence/bluetooth-incoming-20261016/batch1/`.

In the integrated OS, incoming ACL reconnection is board-tested with an
emulated Hands-Free peer in
[docs/evidence/bluetooth-voice-recognition.jsonl](evidence/bluetooth-voice-recognition.jsonl),
while physical Bluetooth headset reconnection remains open.

```sh
python3 checks/bt-acl-incoming.py \
  --source ~/.cache/sunstoneos/sources/bluetooth-hci \
  --spec ~/.cache/sunstoneos/sources/bluetooth-incoming/hci-Core-54.html \
  --output /absolute/new/evidence-directory
```
