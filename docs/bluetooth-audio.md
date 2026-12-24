# Bluetooth headset audio over HCI

The synchronous audio worker binds an established Hands-Free Profile (HFP)
audio-gateway session to SCO or eSCO transport. It exchanges signed 16-bit
8 kHz PCM for CVSD, or transparent H2-framed mSBC with copied 16 kHz PCM, through
standard HCI commands and H4 UART packets. An Orange Pi Zero 3W captured
both formats from a BlueZ Hands-Free emulator. Physical headset interoperability
and audible playback still need qualification.

The Orange Pi is the audio gateway and the headset is the hands-free device.
HFP 1.9 §4.11 permits an audio connection without an active call. Audio admission
requires the actual AG service-level connection, retained RFCOMM/L2CAP/ACL
identity and a current security provider. It does not change call or service
indicators. The existing security owner must establish pairing, keys and encryption.

## Controller configuration precedes every connection

The OS configures HFP before opening any link. It sets the HCI event mask,
reads the connection accept timeout and enables and reads back synchronous
flow control and erroneous-data reporting. Synchronous flow control can
change only when the controller has no connections. A resident gateway
enables page scan later, after the security owner configures Secure
Connections host support. The [controller service](../apps/os/bluetooth.c)
uses `bt_hci_configure_outgoing_audio` in
[the HCI driver](../drivers/bluetooth/bt_hci.c).

Audio admission requires reported HCI version 4.1 through 5.4, SCO and CVSD
features, nonzero synchronous buffers, and the supported-command bits for every
additional operation. Unsupported identity is refused before configuration
mutation. A successful write without the matching readback cannot establish
`synchronous_ready`.

| Operation | HCI opcode | Ownership/result |
| --- | --- | --- |
| Write/read synchronous flow control | `0x0c2f` / `0x0c2e` | Complete and enabled readback before any ACL |
| Write/read erroneous-data reporting | `0x0c5b` / `0x0c5a` | Complete and enabled readback before any ACL |
| Read remote supported features | `0x041b` | Status followed by the matching ACL feature event |
| Enhanced synchronous setup | `0x043d` | Status followed by synchronous Connection Complete |
| Enhanced synchronous accept | `0x043e` | Actual incoming request, then Status and Connection Complete |
| Reject synchronous request | `0x042a` | Actual incoming request, then Status and failed Connection Complete |
| Disconnect | `0x0406` | Status followed by the matching synchronous disconnect event |

Local feature bits do not establish remote capabilities. The audio worker
queries the peer through the same HCI command owner before setup or acceptance.
An incoming request during that query is copied and retains its response bound.
A synchronous request that no link awaits, such as one from the headset while the
AG sets up audio itself, is refused with Reject Synchronous Connection Request
and reason `0x0d`, limited resources. The refusal uses no audio link identity.
One refusal is outstanding at a time. Another unexpected request during that
time, or a refusal that cannot be sent within the response bound, receives no
host reply; the controller refuses it when its accept timeout expires. The
matching failed Synchronous Connection Complete ends the refusal.
The service admits incoming requests only when its UART classification bound
and command response allowance fit the controller's read-back accept timeout.
The receive budget includes FIFO trigger delay and the radio owner's
supervision window. RTS/CTS protects the FIFO while the owner serves Wi-Fi.
An interrupt that waits past the service bound invalidates the audio binding.
See `configure_synchronous` in [the controller service](../apps/os/bluetooth.c).

## Audio uses the standard HCI data path

Enhanced setup and accept select input/output data path zero and transport-unit
size zero, as Core 5.4 §7.1.45 requires for HCI. Both air coding formats are CVSD;
both host coding formats are linear PCM with 16-bit two's-complement samples.
Radio bandwidth is 8,000 octets/s in each direction; host PCM bandwidth is
16,000 octets/s in each direction. The CVSD frame-size fields are 60 bytes.

The fixed profiles follow HFP 1.9 §6.7:

| Profile | Radio packets | Maximum latency | Retransmission effort |
| --- | --- | --- | --- |
| S1 | EV3 | 7 ms | 1 |
| S4 | 2-EV3 | 12 ms | 2 |
| D1 | HV3 | 5 ms | 0 |
| D0 | HV1 | 4 ms | 0 |

An ordinary CVSD link uses S1 when both controllers report eSCO. A confirmed
terminal setup failure permits D1, then D0, when SCO is legal. A command refusal
or uncertain timeout never enters that fallback. A security provider that
reports AES-CCM Secure Connections requires S4 and forbids SCO fallback.
Incoming SCO under that security mode is rejected with reason `0x0e`.

Successful Connection Complete must report the admitted transport and CVSD air
format. SCO interval and radio packet lengths must be zero. An eSCO connection
must report a nonzero interval and packet lengths. Successful remote eSCO
reconfiguration updates the reported interval, retransmission window and packet
lengths; these are separate from HCI packet lengths.

The module also has wired PCM signals on I2S1 pins PG11–PG14. Board wiring and
an enabled PCM build option do not identify the controller's routing command or
framing. This worker therefore does not configure that physical path. Controller-specific physical PCM routing and LC3-SWB remain unimplemented.
The Classic SDK enables mSBC with `SS_CLASSIC_HFP_WIDEBAND`. The gateway
selects mSBC only if the Hands-Free peer offers it and negotiates the codec
before opening audio. A confirmed eligible mSBC setup failure can fall back
to CVSD. The radio owner decodes transparent H2-framed mSBC in 120-sample
frames at 16 kHz. See [the SDK header](../include/sunstone_classic.h) and
[the HFP worker](../apps/os/bluetooth-classic-hfp.c).

## The Classic SDK publishes microphone audio

The gateway publishes `SS_CLASSIC_CONNECTED` when its service-level
connection is ready. With `SS_CLASSIC_HFP_VOICE_RECOGNITION` enabled, the
Hands-Free peer's `AT+BVRA` or a one-byte `ss_classic_send` activates or stops
recognition. The owner reports the change in `SS_CLASSIC_HFP_VOICE` and
opens or closes audio while retaining the service-level connection. Without
that feature, the gateway opens audio when the service-level connection is
ready.

Each audio connection publishes `SS_CLASSIC_AUDIO_CONFIG` with its sample
rate before the first `SS_CLASSIC_HFP_PCM` payload. CVSD delivers the
controller's PCM bytes and packet status. One sample may span two events.
mSBC delivers decoded frames or a loss marker. The owner clears the mSBC
decoder history at each audio open so the first frame cannot contain
samples from a previous connection. When the event queue fills,
the owner drops PCM and reports the drop count once space returns. It
continues draining the HCI receive stream so other links can progress.

The public HFP send operation controls voice activation. The gateway sends
CVSD zero samples or valid mSBC silence while the synchronous link is open.
The SDK provides no HFP application playback operation.

## Credits and retained records have separate owners

ACL and synchronous packets use separate controller credit pools. The shared
Number Of Completed Packets dispatcher validates every handle, duplicate and
count in an entire event before mutating either pool. Synchronous packets
retire only through their own handle and generation. UART acceptance does not
return controller credits or prove peer playback.

A successful disconnect returns credits for fully submitted synchronous
packets and leaves their copied results marked `FLUSHED`. That result records
uncertain delivery. Queued packets become `NOT_SENT`. A partially transmitted
H4 frame makes disconnect uncertain and retains the complete stack lifetime.
Unknown successful synchronous connections fault with their event retained.
The link worker releases an unrelated failed completion without assigning a
handle, and late records remain owned.

The worker copies up to eight TX and eight RX records. TX accepts complete
16-bit samples, with even length from 2 through the lesser of the reported
controller capacity and 254 bytes. The caller supplies actual playback or
silence samples. RX preserves HCI packet segmentation, including odd lengths,
and packet status: good, possibly invalid, lost, or partly lost. The consumer
must carry incomplete samples across packet boundaries and preserve loss
metadata. Acquisition serials are host ordering information, not RF timestamps.

When copied RX storage is full, the exact already-classified H4 record remains
owned. Known held records acquired before a confirmed disconnect can still
drain afterward; the disconnect serial excludes newly acquired late packets. The worker retries only those recorded serials, in order. An unrelated
old packet cannot acquire a later audio handle merely because capacity returns.
Generic lower record consumers must leave these synchronous records to the
audio owner. RTS/CTS, UART service latency and buffer capacity need an actual platform
scheduling proof; a scalar supplied by a caller does not establish it.

## The owner task retains the complete lifetime

One task serializes all Bluetooth workers. Register one audio manager after
optional configuration and ACL handoff. The manager, AG sessions, callbacks,
security contexts and all lower backing remain alive through controller
recovery. They must occupy disjoint storage. Public fields are read-only.

Each audio poll performs one lower step, bounded fixed-size scans and at most
one new command or data submission. Other serialized upper workers may advance
HCI. ACL invokes the audio preparation callback before and after HCI advancement
so a completed synchronous UART submission becomes visible before credit
processing. A pending synchronous acknowledgement prevents another ACL command
from replacing its HCI ownership before classification.

Close the synchronous link before locally closing its parent AG or ACL.
Security revocation, parent loss, deadline expiry and transport failure retain
all unresolved ownership. A late observation cannot publish a usable audio
link. Confirmed closure retains terminal TX results and received audio until
explicit release.

The audio worker has a bounded pool of synchronous link slots. An ordinary
open cannot reuse a slot for the same peer. `bt_sco_reopen` can reuse a closed
slot after a successful Disconnection Complete from either side, or after
a refused setup that acquired no handle. When a local Disconnect waits for
completion, that event must follow its command acknowledgment. A timeout
with uncertain controller state cannot establish closure.

Reopen requires the same live AG, ACL, security generation and controller
binding. Every old copied TX result and RX packet must be acknowledged. Held
H4 records, staged bytes, partial frames, active transmissions and outstanding
commands defer admission. A successful call assigns a fresh nonzero audio
generation without wrapping; refusal leaves the old link and output generation
unchanged. Admission performs fixed scans and no UART access.

This policy relies on the ordered H4 transport and a conforming controller.
Core 5.4 Volume 4, Part E sections 4.3, 5.3, 7.7.5 and 7.7.19 free buffers and
delete the handle after successful disconnect, permit handle reuse and exclude
later completed-packet reports for that connection. Host generations cannot
distinguish a faulty controller's stale packet after it reassigns the same
numeric handle. HFP 1.9 section 4.12 permits releasing audio while retaining the
service connection; section 4.11.3 permits retaining its selected codec.

The focused `checks/bt-sco.py --reopen` check exercises five reopens in the
same slot with controller handle zero. It checks old-generation refusal,
held/copied data, partial and staged H4 data, pending commands, changed security,
counter exhaustion, remote closure and rearm after setup refusal.
These checks exercise controller ordering in the host model.

## Source and validation scope

The original Apache-2.0 runtime implements wire semantics from Bluetooth Core
5.4, Volume 4, Part E §§5.4.3, 7.1.28, 7.1.45–46, 7.3.36–37 and 7.7.35–36,
and HFP 1.9 §§4.11 and 6.7. Supported-command positions come from the Core HCI
command table. It contains no copied Linux implementation code.

The pinned Linux headers provide independent packed layout comparisons in the
external fixture. Their original license notices remain with those extracts.
The published `hci_conn.c` CVSD setup provides a second reference for codec
fields and safe profiles. The fixture uses zero transport-unit sizes for the
standard HCI path required by the primary specification.

The focused composition uses the actual UART, H4, configured HCI, incoming ACL,
SDP, RFCOMM and AG workers. It covers audio configuration/readback, complete
enhanced-command bytes, incoming and outgoing setup, security-dependent
fallback, typed mixed credits, loss metadata, retained buffers and faults.
The board fixture on port 3-3 received 512 contiguous 8 kHz samples of a
500 Hz tone over CVSD, without loss in the capture window
(`1797106130390980930-76974796`). On port 3-1, a BlueZ Hands-Free emulator
sent two 1,024-sample 16 kHz mSBC captures. The gateway selected mSBC once,
reopened audio for the second activation and reported no loss
(`1797195349316149197-578dc75a`). The emulator also exercised CVSD service
reconnect after a peer outage and peer-initiated release
(`1797208031365862405-9ace08f4`).
[Radio evidence](evidence/radio.jsonl) and
[voice activation evidence](evidence/bluetooth-voice-recognition.jsonl)

Qualify a physical headset through pairing, activation, capture, audio close
and reconnection on the native SDK path. Record capture loss and UART service
delay with concurrent Wi-Fi traffic and HID input. The emulator runs establish
neither audible playback nor the timing of a physical headset.

Primary references: [Core 5.4 HCI specification](https://www.bluetooth.com/wp-content/uploads/Files/Specification/HTML/Core-54/out/en/host-controller-interface/host-controller-interface-functional-specification.html),
[HFP 1.9](https://www.bluetooth.org/DocMan/handlers/DownloadDoc.ashx?doc_id=574215),
and the pinned [published CVSD setup](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/net/bluetooth/hci_conn.c).
