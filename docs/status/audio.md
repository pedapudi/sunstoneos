# Audio

The integrated OS provides finite and continuous I2S0 header capture, experimental finite
and continuous output, immediate or paced PCM replay, and Bluetooth Hands-Free Profile
(HFP) audio. The
board has no built-in microphone and no external I2S microphone is attached.
I2S1 Bluetooth PCM has no OS service. HDMI playback is experimental.
[Board wiring](../board-wiring.md) · [I2S0 interface](../i2s.md)

## Capabilities

| Path | Evidence and limits |
| --- | --- |
| [Borrowed I2S periods](../../include/sunstone_audio_stream.h) | The [host owner model](../../checks/dma-audio-owner.c) covers retained capture loans, lost frames, direct fill of playback DMA slots and late commit after stop. External timing remains open. |
| [USB input](usb.md) | The [microphone API](../../include/sunstone_usb_mic.h) exposes one signed mono stream at a supported rate. Host models only. |
| I2S0 finite and cyclic receive in the integrated OS | The host model exercises the shared DMA0/I2S0 owner, concurrent RAM copies, period delivery, cancellation and overrun. It verifies rollback after partial clock setup and failed DMA submission, including a cyclic failure after enable. A channel that ignores disable fails shutdown after a 10 ms drain timeout in the model. Port 3-3 completed one 2,048-frame mono receive with the pads disabled, closed it and reused DMA0 channel 0 for stereo playback. External samples and cyclic operation still need physical checks. [Owner check](../../checks/dma-audio-owner.py) · [Image check](../../checks/os-image-audio.py) |
| I2S0 finite output | Applications submit whole mono or stereo frames and can reuse the source immediately. The host model switches from 16-bit stereo playback to mono capture with 24 valid bits per 32-bit word, then submits 256-word playback periods. On 3-3, [internal loopback](../i2s.md#internal-playback-check) verified the full 8,176-byte mono payload, 4,096-byte clips in both modes and 257 stereo frames followed by 14 silent words at 16 kHz. The [owner model](../../checks/dma-audio-owner.py) covers source reuse, a single frame, cancellation before and after startup, restart and failed drain. With the pins disabled, 3-3 also verified a concurrent DMA0 copy, cancellation during playback and immediate restart with a different first sample. Header timing and audible output remain open. [Audio records](../evidence/audio.jsonl) |
| I2S0 continuous output | At 16 kHz, [internal loopback on 3-3](../i2s.md#internal-playback-check) verified cancellation, restart and FIFO drain for 4,096 mono samples and 2,041 stereo frames. Switching from 16 kHz mono receive to 44.1 kHz stereo playback also delivered all 2,041 frames and the expected 14 silent words. Flags were clear at queue end and showed underrun at drain. Its onset and header timing remain unverified. |
| I2S0 internal loopback on port 3-3 | A standalone board diagnostic copied 72 receive periods in three 16 kHz mono, 32-bit rounds and exercised cyclic cancellation, drain and raw-ring overrun. The controller routed its transmit pattern internally. [Audio evidence](../evidence/audio.jsonl) |
| I2S0 biased header input on port 3-3 | A returning OS fixture captured 8,192 zero samples in four 4,096-byte periods at 16 kHz mono. Open took 738 µs and capture through stop took 514.143 ms for 512 ms of nominal audio. The fixture drained DMA0 and returned to ROM. The pull-down on the empty input supplied defined silence. [Audio evidence](../evidence/audio.jsonl) |
| Application PCM replay | An application can replay recorded PCM from memory at the original sample rate while I2S capture stays open. Host checks model the I2S device. The OS can exercise the external speech recognizer with recorded 16 kHz mono input while microphone hardware is unavailable. [Replay check](../../checks/os-audio-replay.py) · [Replay API](../../include/sunstone_replay.h) |
| Bluetooth HFP over controller HCI | The gateway delivers 8 kHz CVSD-derived PCM or decodes mSBC to 16 kHz PCM over the radio owner's HCI/UART1 path. With an emulated Hands-Free peer on port 3-1, board runs received 512 contiguous tone samples at 8 kHz and two 1,024-sample tone captures at 16 kHz with voice activation. Reconnect and disconnect were also exercised with that peer. Acoustic input, headset interoperability and uplink playback remain unqualified. [HFP interface](../bluetooth-hfp.md) · [Board evidence](../evidence/bluetooth-voice-recognition.jsonl) |
| Bluetooth module PCM over I2S1 | The schematic connects the module's PCM pins to I2S1. That route needs a native clock, pin and DMA binding and its own qualification. HFP currently delivers audio through UART1. [Board wiring](../board-wiring.md) |
| HDMI audio over I2S3 | The [audio service](../i2s.md#hdmi-output) supports 48 kHz stereo S16LE through DMA0 request 6. The [host model](../../checks/dma-audio-owner.c) covers sink refusal, two playback periods, FIFO drain, unplug and reuse of the channel for header playback. Only the submitting task can stop playback on either route. Serializer drain and sink audio remain unqualified. [Route sources](../hdmi-audio-sources.json) |

The host model switched from 48 kHz stereo playback to 44.1 kHz capture
with 24 valid bits in a 32-bit container, then back to the first clock
family. The [rate check](../../checks/i2s-rates-reference.py) covers both
sets of clock divisors. Clock timing at the header remains unmeasured.

## Open work

1. Qualify finite capture and shutdown through the current shared owner with
   known header input. Measure continuity across DMA periods and exercise error
   return while channel 1 is active. For cyclic receive, measure the margin
   between DMA completion visibility and buffer reuse before relaxing the guard.
2. Select an I2S microphone compatible with the board's signal levels, two
   32-bit wire slots, clock outputs and slot selection. Confirm sample alignment
   and startup time, then capture a known nonzero signal and verify its PCM
   format and frequency. A microphone with 24 valid bits requires a validated
   conversion if the application needs 16 kHz mono signed 16-bit PCM.
   [I2S0 wiring and formats](../i2s.md)
3. Qualify a physical Bluetooth headset through pairing, voice activation,
   capture and disconnect. Verify the negotiated sample rate, loss reporting,
   recognizable microphone input and safe shutdown. Exercise the external
   recognizer through the application ABI with replay before comparing live
   microphone results.
4. Check the first and last PCM words on PB7 against BCLK and LRCK. Verify
   slot order, end silence and shutdown before qualifying playback.
   For HDMI, compare a sink recording against the submitted samples, including
   the last frame. Check continuous playback and unplug during a transfer.

## Evidence

[I2S0 board runs](../evidence/audio.jsonl) record the input, image, scope and
return for each result.

<!-- evidence-table:begin -->
23 records in `docs/evidence/audio.jsonl`; run `tools/evidence.py sync` to regenerate this table.

| Entry or record | Date | Port | Image | Outcome | Verdict | Measurements |
| --- | --- | --- | --- | --- | --- | --- |
| `1793561347028719264-5a2bab37` | 2026-11-01 | 3-3 | `63840ec870d4` | returned | passed | run_total 10.522 s |
| `1793561377196205560-f9163edf` | 2026-11-01 | 3-3 | `63840ec870d4` | returned | passed | run_total 11.743 s, probe_lifetime 1.25424 s, format_rate 16000 Hz, copied_periods 72, copied_frames 18419, irq_notifications 150, closed_rounds 3 |
| `1793561406349236252-f1275fd8` | 2026-11-01 | 3-3 | `63840ec870d4` | returned | passed | run_total 10.963 s |
| `1796979061577757084-4144f485` | 2026-12-11 | 3-3 | `c88099dbcdbf` | watchdog-reset | failed | run_total 22.617 s |
| `1796979347880620475-1b5efa0f` | 2026-12-11 | 3-3 | `3e608719ebf7` | failure-return | failed | run_total 23.058 s |
| `1796980148312100404-afade22c` | 2026-12-11 | 3-3 | `7561ea004381` | watchdog-reset | failed | run_total 22.893 s |
| `1796980580783607303-d1100aed` | 2026-12-11 | 3-3 | `b4c7e4eda661` | watchdog-reset | failed | run_total 21.264 s, owner_stage 4, dma_phase 7, dma_result 4 |
| `1796980857671345831-7f724b80` | 2026-12-11 | 3-3 | `d71ccbb2681c` | watchdog-reset | failed | run_total 22.711 s, owner_stage 4, dma_phase 7, dma_result 4 |
| `1796981094280788464-dfa4e4a6` | 2026-12-11 | 3-3 | `6e66bf6ffe9f` | returned | passed | run_total 24.094 s, application_open 738 µs, capture_and_stop 514143 µs, nominal_payload_time 512000 µs, captured_frames 8192 count, period_frames 2048 count, copied_periods 4 count, application_wakes 4 count, nonzero_samples 0 count |
| `1797920333834437371-e8b1a0de` | 2026-12-21 | 3-3 | `417ed425d803` | watchdog-reset | failed | run_total 19.806 s, fault_step 12, detail 6 |
| `1797920558949491511-15871371` | 2026-12-21 | 3-3 | `ba29f6e2a18e` | returned | failed | run_total 18.278 s, samples 2048, silent 8, mismatches 0, queue_count 1983, drain_count 2112, fifo_free 56 words, queue_ista 0, drain_ista 80 |
| `1797920818124279114-cdf5beef` | 2026-12-21 | 3-3 | `bdf2c813e9f5` | returned | passed | run_total 18.015 s, samples 2048, silent 8, mismatches 0, queue_count 1983, drain_count 2112, fifo_free_at_drain 128 words, elapsed 133079 µs |
| `1797921648556890480-a78432a8` | 2026-12-21 | 3-3 | `3879030b0d6c` | watchdog-reset | failed | run_total 18.24 s, channels 2, drain_count 1056, fault 0 x12000420 |
| `1797921783441754049-73aaf830` | 2026-12-21 | 3-3 | `21c8888e7413` | returned | passed | run_total 18.171 s, channels 2, samples 2048, silent 8, mismatches 0, queue_count 991, queue_buffered 72 words, drain_count 1056, drain_buffered 0 words, elapsed 66774.2 µs |
| `1797976366229575515-cb6e3a26` | 2026-12-22 | 3-3 | `046c97780884` | returned | passed | run_total 18.229 s, channels 2, samples 514, silent 14, mismatches 0, queue_count 227, queue_buffered 72 words, drain_count 292, drain_buffered 0 words, elapsed 19036.2 us |
| `1797978113374110375-4289bbcf` | 2026-12-22 | 3-3 | `5a0543d97659` | returned | passed | run_total 18.295 s, copy_bytes 1028 bytes, copy_ticks 13997 ticks, elapsed_ticks 461310 ticks, samples 514, mismatches 0, leading 0, silent 14, queue_count 227, queue_buffered 72 words, drain_count 292, drain_buffered 0 words |
| `1797983798661576732-c6d12616` | 2026-12-22 | 3-3 | `da82f77d7ee7` | returned | passed | run_total 18.111 s, copy_ticks 13610, elapsed_ticks 468942, mismatches 0, leading 0, silent 14, queue_count 227, queue_buffered 72 words, drain_count 292, drain_buffered 0 words |
| `1797996402795870699-4a90291f` | 2026-12-23 | 3-3 | `60b2639ae137` | returned | passed | run_total 18.193 s, samples 4088, silent_words 8, transfer 8192 B, mismatches 0, leading_words 0, elapsed 260179 µs, queued_fifo 72 words, drained_fifo 0 words, drained_count 4152 words |
| `1798000995892819586-72d6741a` | 2026-12-23 | 3-3 | `b08bb2e22bcc` | returned | passed | run_total 18.317 s, stream_periods 4, period_words 1024, first 1, last 4096, mismatches 0, queue_txcnt 5047, queue_ista 0, queue_buffered_words 72, elapsed 376120 µs |
| `1798002697794311735-65b784d5` | 2026-12-23 | 3-3 | `6420f67a8928` | returned | passed | run_total 18.334 s, stream_periods 4, first 1, last 4096, mismatches 0, queue_txcnt 4031, queue_ista 0, queue_buffered_words 72, drain_txcnt 4160, drain_ista 80, drain_buffered_words 0, elapsed 320679 µs |
| `1798004993082480735-2ed0246e` | 2026-12-23 | 3-3 | `bf0ef9b29ea5` | returned | passed | run_total 18.357 s, frames 2041 frames, silent 14 words, queue_txcnt 2011, drain_txcnt 2076, mismatches 0 |
| `1798006619168099515-21089f6b` | 2026-12-23 | 3-3 | `df939c4b78c3` | returned | passed | run_total 18.492 s, capture 2048 frames, playback 2041 frames, silent 14 words, mismatches 0, queue_txcnt 2011, drain_txcnt 2076 |
| `1798063947231156289-c37868f0` | 2026-12-23 | 3-3 | `dc4942e1fcb2` | returned | passed | run_total 18.35 s, playback 1.4019e+06 ticks, mismatches 0, silent 14 words, queue_txcnt 2011, drain_txcnt 2076, drain_buffered 0 words |
<!-- evidence-table:end -->
