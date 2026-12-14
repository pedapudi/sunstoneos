# Audio

**Status: implemented.**

I2S0 capture, playback, cyclic cancellation and drain use the FreeRTOS DMA
service, the cyclic stream driver and the native cache adapter. The OS links the
I2S0 receive service. Secure EL3 checks and establishes the DMA0 handoff in the
running image (apps/os/dma-open.c). The headset service library
was retired on 2026-12-13; a Bluetooth headset's microphone reaches the
application through the Bluetooth controller service's HFP gateway
([HFP](../bluetooth-hfp.md)). See [OS composition](../designs/one-os-image.md).

**Board-qualified scope:** A standalone returning diagnostic exercises I2S0
internal loopback on port 3-3, including cyclic cancellation, drain and raw-ring
overrun. The returning OS image on that port captured 8,192 mono samples from
an empty header with the I2S0 input pulled low, drained DMA0 and returned to
ROM. External microphone and headset operation remain unqualified.

## Capabilities

| Capability | Status | Key figure | Evidence or design |
| --- | --- | --- | --- |
| Standalone I2S0 internal loopback, cyclic cancellation and drain, raw-ring overrun | qualified on the board | 16 kHz mono, 32-bit samples, 72 copied periods in three rounds | [audio.jsonl](../evidence/audio.jsonl) |
| Returning OS capture from a biased I2S0 input | qualified on the board (returning lifetime, removed 2026-12-13 with its fixture `apps/audio-returning`) | Four 4,096-byte periods at 16 kHz mono. Open took 0.738 ms. Capture through stop took 514.143 ms for 512 ms of nominal PCM time. | [audio evidence](../evidence/audio.jsonl) |
| HDMI audio streaming through I2S3, four 4,096-byte periods, up to 576,000 frames | host-tested (its image was deleted on 2026-12-13 with the session) | 50,177 frames and 50 periods in the modeled run | [design](../history/hdmi-audio-streaming-20261214.md), `hdmi-audio-streaming-software` |
| Bluetooth headset voice-recognition capture (CVSD and mSBC) | host-tested in the controller's HFP gateway; the OS headset library that measured the segments is retired (2026-12-13) | headset library: 2,090,169 owner instructions per 48,000-byte CVSD segment; mSBC decode adds about 36,800 instructions per 60-byte frame | [HFP](../bluetooth-hfp.md), `checks/bt-classic-profiles.py`, `checks/bt-msbc.py`; earlier [design](../designs/bluetooth-voice-recognition.md), `bluetooth-voice-recognition-measure` |
| I2S and native UART owner notification waits | host-tested | modeled quiet I2S/UART rates 1,000 to 0 wakes/s; the retired headset segment client 4 to 0 wakes/s | [audio owner](../designs/dma-audio-owner-events.md), [UART owner](../designs/bluetooth-uart-events.md) |
| Capture buffer from the unified ledger at admission | host-tested | an EL0 write to the capture buffer passes in QEMU and faults when it is taken for EL1 only; the retired headset's state came from the ledger too (headset fixture image `.bss` 3,210,688 to 1,905,296 bytes) | [unified memory](../designs/unified-memory.md) (Device owners), `checks/qemu-os-boot.py` |
| External microphone and headset operation | open | none | open work 3 |

## Open work

1. Measure the unguarded DMA ordering margin.
2. Qualify external microphone and headset operation, including physical pairing, interoperability and safe shutdown.
3. Keep the generic capture and paced or recorded input services independent of the external recognition application.
4. Make the HDMI audio variants configure on their own, or state what they need: `-DSUNSTONE_HDMI_AUDIO_STREAM=ON` alone stops with `HDMI streaming requires audio and USB`, and `-DSUNSTONE_HDMI_AUDIO_USB=ON` alone with `HDMI audio observation requires the finite audio profile` (cmake/a733-hdmi-application.cmake).

## Evidence

Designs: [HDMI audio streaming](../history/hdmi-audio-streaming-20261214.md) (records in `docs/evidence/hdmi-audio-streaming.jsonl`) and [headset voice recognition](../designs/bluetooth-voice-recognition.md) (records in `docs/evidence/bluetooth-voice-recognition.jsonl`).

Board results are records in `docs/evidence/audio.jsonl`; add one with `tools/evidence.py add`. Earlier prose evidence is in [the historical log](../history/status-audio-20261101.md).

<!-- evidence-table:begin -->
9 records in `docs/evidence/audio.jsonl`; run `tools/evidence.py sync` to regenerate this table.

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
<!-- evidence-table:end -->
