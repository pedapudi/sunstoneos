# Headset voice-recognition activation and optional call control

Implemented, host-tested, and board-tested with an emulated BlueZ Hands-Free
peer on port 3-1 (`1797195349316149197-578dc75a` captured two 1,024-sample 16
kHz modified Sub-Band Codec, mSBC, tone clips across voice activations with
zero loss, and `1797208031365862405-9ace08f4` verified Continuously Variable
Slope Delta, CVSD, reconnection). Physical headset
activation latency, live microphone acoustics, and verifying that target
headsets accept an Audio Gateway without call features remain open
([docs/evidence/bluetooth-voice-recognition.jsonl](../evidence/bluetooth-voice-recognition.jsonl)).

SunstoneOS acts as the Hands-Free Profile (HFP) Audio Gateway (AG) so
applications such as speech recognition can capture microphone audio from a
Bluetooth headset. Pressing the headset's voice button (or requesting
activation from the application) starts a recording using HFP 1.9 §4.25
voice-recognition activation (`AT+BVRA`), opening a synchronous audio link only
while recognition is active. Optional call control (`SUNSTONE_BT_HFP_CALL_CONTROL`)
exists for HFP conformance testing and is compiled out of OS images.

## Behavior

**OS radio-owner integration.** Headset voice recognition runs inside the
shared radio owner task in [apps/os/bluetooth.c](../../apps/os/bluetooth.c),
[apps/os/bluetooth-classic.c](../../apps/os/bluetooth-classic.c), and
[apps/os/bluetooth-classic-hfp.c](../../apps/os/bluetooth-classic-hfp.c).
Applications enable it through [include/sunstone_classic.h](../../include/sunstone_classic.h)
by declaring `SS_CLASSIC_HFP_AG` and setting `SS_CLASSIC_HFP_VOICE_RECOGNITION`
(and optionally `SS_CLASSIC_HFP_WIDEBAND` for 16 kHz mSBC) in
`ss_classic_peer.hfp_features`.

- **Voice recognition in the AG engine.** With `voice = 1` passed to
  `bt_hfp_ag_init`, [drivers/bluetooth/bt_hfp_ag.c](../../drivers/bluetooth/bt_hfp_ag.c)
  advertises `BT_HFP_AG_VOICE` (bit 2, value 4) in `+BRSF`, matching the local
  Service Discovery Protocol (SDP) `SupportedFeatures` attribute. The committed
  `recognition` state turns on once Universal Asynchronous Receiver-Transmitter
  1 (UART1) accepts the full `OK` for `AT+BVRA=1` or `+BVRA: 1`, and turns off
  once UART1 accepts `OK` for `AT+BVRA=0` or `+BVRA: 0`.
  - `AT+BVRA=1` answers `OK` only when `voice_admit` is nonzero, the headset
    advertised `BT_HFP_AG_HF_VOICE` (bit 3, value 8) in `AT+BRSF`, the AG is in
    `BT_HFP_AG_READY`, recognition is off, and no `+BVRA` reply is in flight.
  - `AT+BVRA=0` answers `OK` only while recognition is on, emitting no extra
    `+BVRA: 0` (HFP §5).
  - `AT+BVRA=2` and other values answer `ERROR` because enhanced voice
    recognition status is unsupported.
  - `bt_hfp_ag_voice(ag, on)` queues `+BVRA: 1` or `+BVRA: 0` from the host,
    returning `0` while a reply or partial AT line owns Radio Frequency
    Communication (RFCOMM).
- **Host-initiated and headset-initiated capture.** Applications can start or
  stop recognition by calling `ss_classic_send` with a single byte (`1` for on,
  `0` for off, producing no `SS_CLASSIC_TRANSMITTED` event). If the connected
  headset lacks `BT_HFP_AG_HF_VOICE`, `apps/os/bluetooth-classic-hfp.c` tracks
  `local_voice` and opens or closes the synchronous link directly under HFP
  §4.11 without sending `+BVRA`.
- **Event delivery and audio lifecycle.** Whenever recognition changes state,
  the owner publishes `SS_CLASSIC_HFP_VOICE` (`status = 1` on, `0` off). On
  activation, `open_audio` negotiates mSBC (when wideband is enabled and both
  ends support it, falling back to CVSD via `bt_sco_retry_cvsd` on confirmed
  mSBC setup refusal), resets the mSBC decoder (`bt_msbc_resync`) so no audio
  bleeds across recordings, opens or reopens the synchronous link (`bt_sco_open`
  or `bt_sco_reopen`), publishes `SS_CLASSIC_AUDIO_CONFIG` (`8000` or `16000`),
  and streams `SS_CLASSIC_HFP_PCM` events. When recognition turns off, the
  owner sets `discard_stream`, closes the synchronous link (`bt_sco_close`)
  while keeping the RFCOMM service-level connection open, and guarantees that
  the `SS_CLASSIC_HFP_VOICE` stop event is delivered before any new activation
  starts even if the event queue was full (`pending_off`). Applications frame
  and save their own audio segments.
- **Optional call control.** Defining `SUNSTONE_BT_HFP_CALL_CONTROL` compiles
  `bt_hfp_ag_init_calls`, `bt_hfp_ag_call`, `RING`, `+CLIP`, call-state
  indicators, `BT_HFP_AG_CALL_FEATURES` (`352`), and SDP `Network = 1` into
  `bt_hfp_ag.c`. Without it (the OS default), call handling is omitted and
  non-call queries (`AT+CLCC`, `AT+COPS`, `AT+CNUM`, `AT+CLIP`, `AT+CCWA`,
  `AT+CMEE`, and `AT+BCC`) still answer cleanly.

## Data flow, backpressure, and synchronization

The radio owner task alone advances UART1, H4, Host Controller Interface (HCI),
Asynchronous Connection-Less (ACL), Logical Link Control and Adaptation
Protocol (L2CAP), RFCOMM, `bt_hfp_ag`, `bt_sco`, and `bt_msbc` on deferred
UART1 interrupts (`INTID 35`) and absolute protocol deadlines
([bluetooth-uart-events.md](bluetooth-uart-events.md)).

- **CVSD receive.** Incoming synchronous packets carry signed 16-bit
  little-endian 8 kHz pulse-code modulation (PCM) bytes and a two-bit HCI
  packet status. Because
  `bt_sco` preserves raw HCI packet lengths (including odd lengths), a sample
  can span two `SS_CLASSIC_HFP_PCM` events.
- **mSBC receive.** `bt_msbc_receive` parses H2-framed 60-byte units and
  decodes each valid frame into 120 signed 16-bit samples (240 bytes, 7.5 ms at
  16 kHz) using the pinned BlueZ `libsbc` (`drivers/bluetooth/msbc-source.json`).
  A lost or corrupt frame emits an empty `SS_CLASSIC_HFP_PCM` event with
  nonzero status in its time slot.
- **Queue overflow markers.** To prevent a full application event ring from
  stalling H4 receive records or the RFCOMM control channel, the owner drops
  incoming audio when the ring is full and publishes an empty loss marker
  (`status & 3 == 2`, `restored` holding the dropped packet or 7.5 ms frame
  count) once space frees. For CVSD, `ss_classic_hfp_dropped_cvsd_bytes`
  extracts the exact lost byte count from `status >> 2` when all dropped
  packets had known valid lengths (returning `0` when unknown or for mSBC).
- **Uplink silence.** While the synchronous link is open, `silence()` transmits
  60-byte mSBC silence frames every 7.5 ms or CVSD zero samples at 16 kB/s,
  reclaiming completed transmit results in batches via `release_sent()`.
- **Deadlines and faults.** Audio open and close each get two synchronous
  response intervals (`2 × response_timeout_us`). Peer-wait timeouts or overdue
  sent audio packets (`bt_sco_overdue`) or peer L2CAP/RFCOMM/AG faults
  disconnect the peer's ACL link cleanly so the resident gateway can reconnect
  without faulting the controller. On OS shutdown, `os_classic_hfp_close` stops
  `bt_sco`, drains all copied packets until `bt_sco_quiescent`, and then closes
  the AG and RFCOMM channels ([bluetooth-return.md](bluetooth-return.md)).

## Qualified figures

Instruction counts and object sizes below come from AArch64 `-O2`
`-mgeneral-regs-only` Unicorn and object measurements recorded in
[docs/evidence/bluetooth-voice-recognition.jsonl](../evidence/bluetooth-voice-recognition.jsonl)
for `bt_hfp_ag.c` and the earlier segment-loop benchmark. These figures measure
emulated instruction counts and compiled object sizes, while physical board
timings remain open.

| Figure | Value | Record |
| --- | --- | --- |
| `bt_hfp_ag.c` code, call control OFF and ON | 11,572 B and 15,800 B | [budgets](../evidence/bluetooth-voice-recognition.jsonl) `bluetooth-voice-recognition-budgets` |
| `AT+BVRA` line, OFF and ON | 808 and 1,240 instructions | same |
| Owner step, packet in a CVSD segment (at most) and publishing packet | 2,993 and 6,025 instructions | same |
| Owner instructions per 48,000 B CVSD segment | 2,090,169 | `bluetooth-voice-recognition-measure` in the same file |
| Consumer work per segment, excluding WAV conversion | 372 instructions | same |
| `AT+BVRA=1` to committed on and commit to setup accepted (earlier 1 ms polled owner) | 4 polls and 4 polls (13 after a codec list change) | `bluetooth-voice-recognition-budgets` |

The records hold the full budget table, baselines, and measurement method.

## Host checks and board evidence

- **`checks/bt-hfp-ag.py`.** Tests `bt_hfp_ag.c` in both call-control modes
  across split commands, `AT+BVRA` admission and refusals, `+BVRA` commitment
  at UART acceptance, partial-line blocking, expired `+BVRA`, and call-control
  procedures.
- **`checks/bt-sco.py --reopen` and `checks/bt-classic-reconnect.c`.** Verify
  repeated synchronous slot reopen, mSBC-to-CVSD fallback, queue-full stop
  delivery, CVSD lost-byte accounting, and resident gateway reconnection.
- **Board runs with emulated BlueZ Hands-Free peer.** Port 3-1 completed two
  1,024-sample 16 kHz mSBC captures across repeated voice activations with zero
  loss (`1797195349316149197-578dc75a`) and CVSD reconnection
  (`1797208031365862405-9ace08f4`), and port 3-3 ran a 600 s HFP session with
  overlapping 30 s Wi-Fi uploads (`1797215213982103829-768eeafd` in
  [docs/evidence/one-os-image.jsonl](../evidence/one-os-image.jsonl)).

## Limitations and open work

- Enhanced voice-recognition status (`AT+BVRA=2`), recognition text, voice
  tags, echo cancellation, and in-band ringing are not offered, and call
  control stays disabled in OS images.
- `libsbc` builds with `-mgeneral-regs-only`, so mSBC decoding costs roughly
  36,800 instructions per 60-byte frame (about 4.9 million instructions per
  second during capture). Vectorized NEON decoding would require floating-point
  and SIMD context on the radio owner task.
- Physical qualification with a real Bluetooth headset remains open to verify
  pairing against an AG without call features, physical voice-button
  activation, live microphone acoustics, activation latency, and concurrent
  Wi-Fi and HID operation.
