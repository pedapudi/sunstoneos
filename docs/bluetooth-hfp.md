# SunstoneOS provides the Audio Gateway role for a headset

For Bluetooth headset microphone capture, SunstoneOS acts as the Hands-Free
Profile (HFP) Audio Gateway (AG) and the headset acts as the Hands-Free unit
(HF). The headset supplies remote microphone input and speaker output, while
SunstoneOS parses the headset's AT control commands and sends responses. That
role follows HFP 1.9 sections 2.2 and 2.4 regardless of which side initiates
the Bluetooth or Radio Frequency Communication (RFCOMM) connection. HFP section
4.11 permits opening a synchronous audio connection without an active cellular
call, so the gateway always reports truthful call and service indicators (zero
without telephony).

The complete HFP path composes [Service Discovery Protocol (SDP) discovery](bluetooth-sdp.md),
[local AG service discovery](bluetooth-sdp-server.md),
[incoming Asynchronous Connection-Less (ACL) admission](bluetooth-incoming.md),
[RFCOMM serial transport](bluetooth-rfcomm.md), the AG AT command engine in
[drivers/bluetooth/bt_hfp_ag.c](../drivers/bluetooth/bt_hfp_ag.c), the
synchronous audio worker in [drivers/bluetooth/bt_sco.c](../drivers/bluetooth/bt_sco.c),
and the wideband decoder in `drivers/bluetooth/bt_msbc.c`.

In the integrated OS, the Bluetooth controller service runs this stack on the
shared radio owner task ([apps/os/bluetooth.c](../apps/os/bluetooth.c),
[apps/os/bluetooth-classic.c](../apps/os/bluetooth-classic.c),
[apps/os/bluetooth-classic-hfp.c](../apps/os/bluetooth-classic-hfp.c), and
[include/sunstone_classic.h](../include/sunstone_classic.h)). Applications
request the gateway via `SS_CLASSIC_HFP_AG` and configure optional flags in
`ss_classic_peer.hfp_features`. Setting `SS_CLASSIC_HFP_WIDEBAND` negotiates
modified Sub-Band Codec (mSBC) wideband speech decoded to 16 kHz signed 16-bit
little-endian pulse-code modulation (PCM), falling back to 8 kHz Continuously
Variable Slope Delta (CVSD) when the peer lacks wideband support or refuses
mSBC setup. Setting `SS_CLASSIC_HFP_VOICE_RECOGNITION` enables HFP 1.9 §4.25
voice-recognition activation (`SS_CLASSIC_HFP_VOICE`), opening the synchronous
audio link while recognition is active and closing it between activations.

## Resident reconnection and peer ownership

Once an application connects an HFP headset with `ss_classic_connect`, the OS
gateway stays resident for that peer until the application calls
`ss_classic_disconnect` or the OS shuts down. Between connections, it keeps
page scan enabled, publishes the local AG SDP record (handle `0x10000`, RFCOMM
channel 1), and listens on RFCOMM channel 1. Page scan starts after the
security worker finishes Secure Connections host setup because the controller
refuses `Write Secure Connections Host Support` while scanning or paging
(Core 5.4 Vol 4 Part E §7.3.92). Only the configured or bonded peer is
accepted, while other peers expire under the controller's Connection Accept
Timeout. The session's link key remains in owner memory so reconnections reuse
encryption (`SS_CLASSIC_ENCRYPTED` with `restored == 1`) without re-pairing.

When a connection drops or the first page fails, the application receives one
`SS_CLASSIC_DISCONNECTED` event with `restored == SS_CLASSIC_RECONNECTING` and
the disconnect status. When the peer returns, `SS_CLASSIC_CONNECTED` carries
`restored == SS_CLASSIC_ACCEPTED` if the headset initiated or `0` if the
gateway paged. Reconnection policy depends on the disconnect reason.

- **Link loss or failed page.** The gateway pages the headset repeatedly using
  BlueZ's backoff sequence (1, 2, 4, 8, 16, 32, and 64 s, then every 64 s,
  matching `plugins/policy.c:62,65,731` and `src/main.conf:335` in BlueZ
  `0845b8f6`), continuing indefinitely until the headset answers, the
  application calls `ss_classic_disconnect`, or the OS stops.
- **Peer Logical Link Control and Adaptation Protocol (L2CAP) protocol
  violation.** The gateway disconnects the peer, reports
  `SS_CLASSIC_PROTOCOL_ERROR`, and pages again without disturbing other links
  or the Bluetooth Low Energy (LE) host.
- **Security initiation order.** Whichever side opens the ACL link initiates
  authentication and encryption. On a headset-initiated link, the gateway waits
  for the headset to encrypt and starts authentication itself only if the
  headset requests RFCOMM without securing the link first. Avoiding
  simultaneous authentication from both sides prevented Link Manager stalls and
  missed synchronous Disconnect statuses observed on the AIC8800D80 during
  stress testing (951 audio open/close cycles across eight board runs passed
  with zero stalls).
- **Controller hang recovery.** If the controller fails to answer a Host
  Controller Interface (HCI) command within its timeout, the Bluetooth service
  resets and reopens Universal Asynchronous Receiver-Transmitter 1 (UART1)
  after 1 s so saved devices can reconnect.
- **Peer-initiated release or refusal.** After HCI reasons `0x13` (remote user
  terminated), `0x15` (remote power off), `SS_CLASSIC_PROFILE_CLOSED`, or
  refusals (`0x05`, `0x06`, `0x18`, `SS_CLASSIC_PROFILE_REFUSED`), the gateway
  stops paging and waits passively for the headset to reconnect, following HFP
  1.9 §§4.2.2 and 4.3.

Calling `ss_classic_disconnect` ends the resident session, erases the peer's
cached key, disables page scan, and delivers a final `SS_CLASSIC_DISCONNECTED`
with `status == 0` and `restored == 0`, allowing the application to connect a
different peer. `checks/bt-classic-reconnect.c` tests backoff intervals,
wait-only cases, incoming acceptance, and session release on the host. On the
board, case 6 of `bluetooth-check` with `tools/bluetooth_hfp_peer.py --another`
pairs two peers in one boot, and `--reconnect` exercises link loss, extended
unreachability, and peer-initiated reconnection (`1797204663948351767-aea944bd`
and `1797208031365862405-9ace08f4` in
[docs/evidence/bluetooth-voice-recognition.jsonl](evidence/bluetooth-voice-recognition.jsonl)).

## Either device can initiate the control connection

HFP sections 4.2, 6.1, and 6.2 require both AG and HF to support initiating and
accepting L2CAP and RFCOMM channels. The [RFCOMM worker](bluetooth-rfcomm.md)
supports both outbound clients (discovering HF universally unique identifier,
UUID, `0x111e`) and incoming listeners (publishing AG UUID `0x111f` via the
[SDP server](bluetooth-sdp-server.md)) with one credit-based data channel per
session. After a connection ends, the gateway retires the link across `bt_sco`,
`bt_security`, `bt_l2cap`, and `bt_acl` so the same peer can reconnect under a
fresh generation.

## The command engine establishes initial AG control state

[drivers/bluetooth/bt_hfp_ag.c](../drivers/bluetooth/bt_hfp_ag.c) (interface in
[include/bt_hfp_ag.h](../include/bt_hfp_ag.h)) implements the AG service-level
AT state machine over an open, authorized RFCOMM session. `bt_hfp_ag_init`
takes initial indicator values, setup and response timeouts, `codecs` (`0` for
CVSD only or `6` for CVSD and mSBC codec negotiation), and `voice` (`1` to
advertise voice-recognition bit 2). Its `+BRSF` feature bitmap advertises only
voice recognition (bit 2, value 4) and codec negotiation (bit 9, value 512),
matching the local SDP record with `Network = 0`.

One serialized task owns the AG and its lower stack, advancing through
`bt_hfp_ag_step` or `bt_hfp_ag_pump` (used by `apps/os/bluetooth-classic-hfp.c`
after L2CAP steps). Service-level setup executes four AT exchanges in order.

1. `AT+BRSF=<features>` records the headset's 32-bit feature bitmap and replies
   `+BRSF: <AG features>` and `OK` (adding `352` only when optional call
   control is compiled in).
2. `AT+CIND=?` returns the seven indicator descriptors (service, call, call
   setup, held call, signal, roaming, battery charge).
3. `AT+CIND?` returns their current caller-supplied values.
4. `AT+CMER=3,0,0,1` enables indicator reporting. The engine enters
   `BT_HFP_AG_READY` once the final `OK` finishes entering UART1.

After setup, `bt_hfp_ag_indicators` emits `+CIEV` updates for enabled
indicators (sending call before call setup and coalescing intermediate updates
while a reply occupies RFCOMM). The engine also handles `AT+BIA` (keeping call,
call-setup, and held-call indicators enabled), `AT+VGM` and `AT+VGS` (0 through
15, stored without altering local codecs), `AT+COPS=3,0` and `AT+COPS?`
(returning `+COPS: 0`), `AT+CNUM` (`OK`), `AT+CLCC` (`OK`), `AT+CLIP`,
`AT+CCWA`, `AT+CMEE`, and `AT+BCC` (counting audio requests under codec
negotiation, returning `+CME ERROR: 3` after `AT+CMEE=1` when refused).

Incoming AT commands are delimited by carriage returns, parsed
case-insensitively with spaces stripped up to `BT_HFP_AG_LINE` (128) non-space
bytes. Overlong or unknown lines drain through their terminator and answer
`ERROR`. Responses occupy at most `BT_HFP_AG_RESPONSE` (256) bytes, fragmenting
to the RFCOMM Maximum Transmission Unit (MTU) with one fragment in flight at a
time. Each step consumes 1
to 512 input bytes, handles at most one command, and submits at most one
response fragment. `bt_hfp_ag_close` closes RFCOMM cleanly under its own
deadline, and `bt_hfp_ag_release` detaches after `BT_HFP_AG_CLOSED`.

## The headset button starts voice recognition

Under HFP 1.9 §4.25, pressing the headset's voice button sends `AT+BVRA=1` to
start voice capture. The AG field `recognition` transitions to `1` once UART1
accepts the complete `OK` for `AT+BVRA=1` or complete `+BVRA: 1`, and back to
`0` once UART1 accepts `OK` for `AT+BVRA=0` or `+BVRA: 0`.

- `AT+BVRA=1` returns `OK` when `voice_admit` is nonzero (the sole writable
  application field on `struct bt_hfp_ag`), the headset set `BT_HFP_AG_HF_VOICE`
  (bit 3, value 8) in `AT+BRSF`, the AG is ready, and recognition is off.
- `AT+BVRA=0` returns `OK` when recognition is on, emitting no trailing
  `+BVRA: 0` (HFP §5).
- `AT+BVRA=2` and all other values return `ERROR` because enhanced voice
  recognition is unsupported.
- `bt_hfp_ag_voice(ag, on)` queues `+BVRA: 1` or `+BVRA: 0` from the host side,
  returning `0` while another reply or partial command owns RFCOMM.

In `apps/os/bluetooth-classic-hfp.c`, the OS gateway sets `voice_admit = 1`
while running, publishes `SS_CLASSIC_HFP_VOICE`, opens synchronous audio when
recognition starts, and closes synchronous audio (`bt_sco_close`) when
recognition ends, reopening (`bt_sco_reopen`) on the next activation.
Board qualification with a physical headset must still verify that target
headsets accept an AG with `Network = 0` and no call features and trigger
`AT+BVRA=1` from their physical button.

## The call-control build option adds the mandatory call procedures

`SUNSTONE_BT_HFP_CALL_CONTROL` is an optional compile-time macro in
`drivers/bluetooth/bt_hfp_ag.c` (always disabled in OS images and exercised by
`checks/bt-hfp-ag.py`) that adds HFP Table 3.1 call procedures for conformance
testing. When enabled, `bt_hfp_ag_init_calls` configures a `RING` interval (1
µs to 60 s) and advertises `BT_HFP_AG_CALL_FEATURES` (`352`, covering call
rejection, enhanced call status, and extended error codes) alongside SDP
`Network = 1`.
It tracks at most one call (`held` always zero), accepts application events via
`bt_hfp_ag_call` (`INCOMING`, `ALERTING`, `ACTIVE`, `END`), and handles `ATA`,
`AT+CHUP`, `ATD<number>;`, `AT+BLDN`, `AT+VTS=<digit>`, `AT+CLCC`, `RING`,
`+CLIP`, and `+CME ERROR: 3` or `30` (`ATD>` memory dialing returns `ERROR`).
Three-way calling, in-band ringing, and echo cancellation are never advertised.

## Microphone samples require a separate synchronous audio path

HFP sections 2.3 and 4.11 separate the RFCOMM service-level control link from
the Synchronous Connection-Oriented (SCO) or Enhanced SCO (eSCO) audio link. In
SunstoneOS, [drivers/bluetooth/bt_sco.c](../drivers/bluetooth/bt_sco.c) manages
the synchronous link over HCI, carrying 8 kHz linear PCM for CVSD or
transparent H2-framed mSBC decoded by `bt_msbc.c` to 16 kHz PCM
([bluetooth-audio.md](bluetooth-audio.md)). Low Complexity Communication Codec
super-wideband (LC3-SWB) and physical Inter-IC Sound 1 (I2S1) PCM routing
remain unimplemented.

## Primary and implementation references

Protocol rules follow
[Hands-Free Profile 1.9](https://www.bluetooth.org/DocMan/handlers/DownloadDoc.ashx?doc_id=574215)
(cached SHA-256
`56f5fcce59cc4342c38d13ed44cc87b28ce73d1f2214dc909d121c378575fa41` in
`~/.cache/sunstoneos/sources/bluetooth-hfp/`, sections 2.2 through 2.4, 4.2,
4.11, 4.25, 5, 6.1 through 6.3, 6.7, and 7.2) and
[3GPP TS 27.007 version 6.8.0](https://www.etsi.org/deliver/etsi_ts/127000_127099/127007/06.08.00_60/ts_127007v060800p.pdf)
sections 3.1 and 4.1. BlueZ revision
`0845b8f6ef2ac004b1c953cf4fe4ca3458cd8e36` (`src/shared/hfp.h`, `hfp.c`,
`unit/test-hfp.c`) serves as a reading reference outside the repository while
runtime code is original Apache-2.0 C.

## Validation composes the actual incoming stack

The host check [checks/bt-hfp-ag.py](../checks/bt-hfp-ag.py) builds and runs
the real UART, H4, HCI, incoming ACL, L2CAP, SDP server, RFCOMM, and AG code
both without and with `SUNSTONE_BT_HFP_CALL_CONTROL` under AddressSanitizer and
UndefinedBehaviorSanitizer, verifying split and batched commands, MTU
fragmentation, indicator masks, gain reports, malformed input, backpressure,
security revocation, voice-recognition rules, call-control flows, and AArch64
compilation (archived under
`~/.cache/sunstoneos/evidence/bluetooth-hfp-ag-20261016/`).

On the board, emulated BlueZ Hands-Free runs on ports 3-1 and 3-3 verified 8
kHz CVSD capture (`1797106130390980930-76974796`), repeated 16 kHz mSBC
voice-recognition activations (`1797195349316149197-578dc75a`), reconnection
after outage and release (`1797208031365862405-9ace08f4`), and 600 s HFP
operation overlapping two 30 s Wi-Fi uploads (`1797215213982103829-768eeafd`).
Physical Bluetooth headset pairing, live microphone acoustics, and uplink
playback remain open ([bluetooth-voice-recognition.md](designs/bluetooth-voice-recognition.md)).
