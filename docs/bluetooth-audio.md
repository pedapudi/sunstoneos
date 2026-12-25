# Bluetooth headset audio over HCI

The synchronous audio worker in [drivers/bluetooth/bt_sco.c](../drivers/bluetooth/bt_sco.c)
(interface in [include/bt_sco.h](../include/bt_sco.h)) binds an established
Hands-Free Profile (HFP) Audio Gateway (AG) session to a Synchronous
Connection-Oriented (SCO) or Enhanced SCO (eSCO) audio link over standard Host
Controller Interface (HCI) commands and H4 Universal Asynchronous
Receiver-Transmitter (UART) packets. It transfers signed 16-bit 8 kHz
pulse-code modulation (PCM) for Continuously Variable Slope Delta (CVSD) audio,
or transparent H2-framed modified Sub-Band Codec (mSBC) bytes decoded to 16 kHz
PCM. Board runs on the Orange Pi Zero 3W captured both CVSD and mSBC streams
from an emulated BlueZ Hands-Free peer, while physical headset interoperability
and uplink playback remain open.

The Orange Pi operates as the Audio Gateway and the headset as the Hands-Free
unit. HFP 1.9 §4.11 permits opening an audio link without an active call, so
audio admission requires a ready AG service-level connection, intact Radio
Frequency Communication (RFCOMM), Logical Link Control and Adaptation Protocol
(L2CAP), and Asynchronous Connection-Less (ACL) generations, and an active
security proof without altering call or service indicators.

## Controller configuration precedes every connection

Before opening any link for HFP, the controller service
([apps/os/bluetooth.c](../apps/os/bluetooth.c)) calls
`bt_hci_configure_outgoing_audio` in
[drivers/bluetooth/bt_hci.c](../drivers/bluetooth/bt_hci.c) to set the HCI
event mask, read back the Connection Accept Timeout, and enable and read back
synchronous flow control and erroneous-data reporting. Synchronous flow control
can change only while zero connections exist. A resident HFP gateway enables
page scan later, after the security worker configures Secure Connections host
support.

Admission (`bt_hci_synchronous_supported`) requires HCI version 4.1 through
5.4, local SCO and CVSD features, nonzero synchronous buffers, and supported
command bits for all required synchronous opcodes. Every writable setting must
match its readback before `synchronous_ready` is set.

| Operation | HCI opcode | Ownership and result |
| --- | --- | --- |
| Write and read synchronous flow control | `0x0c2f` and `0x0c2e` | Command Complete with enabled readback before any ACL |
| Write and read erroneous-data reporting | `0x0c5b` and `0x0c5a` | Command Complete with enabled readback before any ACL |
| Read remote supported features | `0x041b` | Command Status followed by matching ACL feature event |
| Enhanced synchronous setup | `0x043d` | Command Status followed by Synchronous Connection Complete |
| Enhanced synchronous accept | `0x043e` | Incoming request, then Command Status and Synchronous Connection Complete |
| Reject synchronous request | `0x042a` | Incoming request, then Command Status and failed Synchronous Connection Complete |
| Disconnect | `0x0406` | Command Status followed by matching Disconnection Complete |

Because local controller features do not reveal remote headset capabilities,
`bt_sco` queries the peer with `Read Remote Supported Features` before setup or
acceptance. An unexpected synchronous request (for example from a peer while
the AG is initiating setup) receives `Reject Synchronous Connection Request`
with reason `0x0d` (limited resources), one refusal at a time, while any second
concurrent unexpected request expires under the controller's accept timeout.

Incoming synchronous requests are admitted only when UART1 classification
latency plus the command response timeout fits under the controller's read-back
Connection Accept Timeout (`configure_synchronous` in
[apps/os/bluetooth.c](../apps/os/bluetooth.c)). That latency budget includes
the four half-first-in, first-out (FIFO) buffer trigger intervals plus the 1 s
radio task supervision window, while hardware Request to Send and Clear to Send
(RTS/CTS) flow control protects UART1 during Wi-Fi passes. Any interrupt waiting past the service
window faults `bt_sco` with `BT_SCO_IDENTITY` (`BT_SCO_SITE_BINDING`).

## Audio uses the standard HCI data path

Enhanced setup and accept select input and output data path `0` and
transport-unit size `0` for HCI transport (Core 5.4 Vol 4 Part E §7.1.45).
For CVSD, both air coding formats are CVSD and both host coding formats are
signed 16-bit two's-complement linear PCM, with 8,000 octets/s radio bandwidth,
16,000 octets/s host PCM bandwidth, and 60-byte frame size.

Fixed CVSD parameter sets follow HFP 1.9 §6.7.

| Profile | Radio packets | Maximum latency | Retransmission effort |
| --- | --- | --- | --- |
| S1 | EV3 | 7 ms | 1 |
| S4 | 2-EV3 | 12 ms | 2 |
| D1 | HV3 | 5 ms | 0 |
| D0 | HV1 | 4 ms | 0 |

Standard CVSD links select `S1` when both ends advertise eSCO, falling back to
`D1` and then `D0` only after confirmed terminal setup failure when SCO is
permitted. When the security provider reports AES-CCM Secure Connections,
`bt_sco` requires `S4`, forbids SCO fallback, and rejects incoming SCO with
reason `0x0e`. On `Synchronous Connection Complete`, SCO must report zero
interval and packet lengths while eSCO must report nonzero values. Remote eSCO
reconfiguration events update reported air-link parameters independently of HCI
packet lengths.

Although the schematic wires the module's PCM pins to Inter-IC Sound 1 (I2S1,
pins PG11 through PG14), vendor PCM routing commands and framing are
unverified, so this worker uses HCI over UART1 only. Physical I2S1 PCM routing
and Low Complexity Communication Codec super-wideband (LC3-SWB) remain
unimplemented.

Enabling `SS_CLASSIC_HFP_WIDEBAND` in [include/sunstone_classic.h](../include/sunstone_classic.h)
negotiates transparent H2-framed mSBC (`T1`/`T2` eSCO) when both controller and
headset support it, falling back to CVSD via `bt_sco_retry_cvsd` on confirmed
mSBC setup refusal. [apps/os/bluetooth-classic-hfp.c](../apps/os/bluetooth-classic-hfp.c)
decodes mSBC into 120-sample (240-byte) 16 kHz frames.

## The Classic SDK publishes microphone audio

The HFP gateway emits `SS_CLASSIC_CONNECTED` once the service-level connection
reaches `BT_HFP_AG_READY`. With `SS_CLASSIC_HFP_VOICE_RECOGNITION`, either the
headset's `AT+BVRA` command or a one-byte `ss_classic_send` turns voice
recognition on or off, emitting `SS_CLASSIC_HFP_VOICE` and opening or closing
the synchronous audio link while keeping the RFCOMM control link alive. Without
voice recognition, audio opens immediately with the service-level connection.

Before the first `SS_CLASSIC_HFP_PCM` payload of each audio link, the owner
publishes `SS_CLASSIC_AUDIO_CONFIG` with `status` equal to `8000` (CVSD) or
`16000` (mSBC) and clears the mSBC decoder history (`bt_msbc_resync`) so no
samples bleed across recordings. CVSD events carry raw PCM bytes and the HCI
packet status (samples may span event boundaries), while mSBC events carry one
decoded 7.5 ms frame or an empty loss marker. When the application event queue
fills, the owner drops incoming PCM and emits a loss marker once space returns
so HCI drains continuously for other links. While audio is open, the gateway
transmits CVSD zero samples or valid 60-byte mSBC silence frames every 7.5 ms
in the uplink direction, as the SDK exposes no HFP application playback path.

## Credits and retained records have separate owners

Synchronous packets use their own controller credit pool separate from ACL.
The shared `Number Of Completed Packets` dispatcher validates every handle,
duplicate, and count across the entire event before updating either pool.
Synchronous credits retire only against their matching handle and generation.
UART acceptance never returns controller credits or proves remote speaker
playback.

A matched `Disconnection Complete` returns credits for `BT_SCO_SENT` packets on
that handle (marking descriptors `BT_SCO_FLUSHED`) and marks queued packets
`BT_SCO_NOT_SENT`. A disconnect during a partially emitted H4 frame leaves the
controller state uncertain and retains the transport lifetime.

`struct bt_sco` owns `BT_SCO_PACKETS` (8) transmit and 8 receive packet buffers
of up to `BT_SCO_BYTES` (255) bytes. `bt_sco_send` accepts even lengths from 2
to `min(mtu, 254)` bytes for CVSD, or 1 to `min(mtu, 255)` bytes for
transparent mSBC. Incoming packets preserve HCI segmentation (including odd
lengths) and the two-bit packet status (good, possibly invalid, lost, partly
lost), with `acquired` recording the H4 receive serial, because the controller
supplies no radio-frequency timestamp. When all 8 RX buffers are full, exact classified H4 record serials
stay held in `held_rx` and drain in order as slots free, even across disconnect
for records acquired before `Disconnection Complete`.

## The owner task retains the complete lifetime

One serialized task owns all Bluetooth workers. Register `bt_sco_init` once
after HCI audio configuration and ACL handoff, keeping all structs, callbacks,
and `held_rx` storage disjoint and alive through recovery. ACL invokes the
synchronous `prepare` callback before and after HCI steps so UART transmission
completion becomes visible before credit dispatch, and pending synchronous
command acknowledgements block competing ACL commands.

Close synchronous links before closing parent AG or ACL links. When a peer-wait
phase (`BT_SCO_FEATURE_WAIT`, `BT_SCO_SETUP_WAIT`, `BT_SCO_DISCONNECT_QUEUED`,
`BT_SCO_DISCONNECT_WAIT`) or sent audio packet exceeds its timeout (`BT_SCO_ANSWER_US`
is 30 s matching the Link Manager Protocol, LMP, response timeout),
`bt_sco_overdue` lets the Classic owner disconnect the peer's ACL link cleanly
while leaving the HCI controller and other links running.

`bt_sco_reopen` reuses a closed synchronous slot on the same live AG, ACL, and
security generation after matched local disconnection (or refused setup with no
handle) once all copied packets are released and H4 is idle, assigning a fresh
nonzero generation. After an ACL link closes, `bt_sco_retire` frees its closed
synchronous slot so a subsequent ACL reconnection can open audio again. Core
5.4 Vol 4 Part E §§4.3, 5.3, 7.7.5, and 7.7.19 guarantee that matched
disconnection frees buffers and deletes the handle, while HFP 1.9 §§4.11.3 and
4.12 permit closing and reopening audio under the retained codec selection.

`checks/bt-sco.py --reopen` exercises five consecutive reopens in one slot on
handle 0, testing stale generation refusal, held packets, staged H4 bytes,
pending commands, security change, counter exhaustion, remote close, and
rearm after setup refusal.

## Source and validation scope

`bt_sco.c` is original Apache-2.0 C implementing Bluetooth Core 5.4 Vol 4 Part
E §§5.4.3, 7.1.28, 7.1.45 through 7.1.46, 7.3.36 through 7.3.37, and 7.7.35
through 7.7.36 and HFP 1.9 §§4.11 and 6.7. Pinned Linux headers and
`net/bluetooth/hci_conn.c` provide independent structure and codec reference
checks in external host fixtures.

Host models compose `bt_sco.c` with the real UART, H4, configured HCI, incoming
ACL, SDP, RFCOMM, and AG workers. On the Orange Pi Zero 3W against an emulated
BlueZ Hands-Free peer, board runs established three milestones.

- **CVSD tone capture (`1797106130390980930-76974796`, port 3-3).** Captured
  512 contiguous 8 kHz samples of a 500 Hz tone with zero loss in the capture
  window.
- **Repeated mSBC voice activations (`1797195349316149197-578dc75a`, port 3-1).**
  Negotiated mSBC once, captured 1,024 samples at 16 kHz, closed and reopened
  audio for a second 1,024-sample capture, and reported zero packet loss.
- **Service reconnect (`1797208031365862405-9ace08f4`, port 3-1).** Exercised
  CVSD reconnection after peer outage and peer-initiated release.

See [docs/evidence/radio.jsonl](evidence/radio.jsonl) and
[docs/evidence/bluetooth-voice-recognition.jsonl](evidence/bluetooth-voice-recognition.jsonl).
Physical headset pairing, button activation, live microphone acoustics, uplink
playback, and concurrent Wi-Fi plus HID timing remain open for qualification.

Primary references are the
[Core 5.4 HCI specification](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-54/out/en/host-controller-interface/host-controller-interface-functional-specification.html),
[HFP 1.9](https://www.bluetooth.org/DocMan/handlers/DownloadDoc.ashx?doc_id=574215),
and the pinned [Linux CVSD setup](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/net/bluetooth/hci_conn.c).
