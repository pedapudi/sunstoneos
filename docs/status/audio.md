# Audio

**Status: implemented.**

I2S0 capture, playback, cyclic cancellation and drain run through the FreeRTOS DMA service, the cyclic stream driver and the native cache adapter.

Every OS image links I2S capture. A session would start it only by granting the `audio-i2s` device, and `tools/session.py` refuses that grant: `tools/session-facts.json` pins no audio extent and no DMA0 authority. No board run can therefore exercise OS audio; the board-qualified loopback results below come from a standalone probe image. Close this gap together with the DMA service facts ([memory and DMA status](memory-dma.md#dma)) when an application first needs audio or DMA. The headset capture service, with the Bluetooth stack and mSBC, is a library linked into an image whose application declares the headset device ([design](../designs/one-os-image.md)).

**Board-qualified scope:** Internal I2S0 loopback capture and playback, cyclic
cancellation and drain, and raw-ring overrun pass a returning board diagnostic
on port 3-3. External microphone and headset operation remain unqualified.

## Capabilities

| Capability | Status | Key figure | Evidence or design |
| --- | --- | --- | --- |
| I2S0 loopback capture and playback, cyclic cancellation and drain, raw-ring overrun | qualified on the board | 10.5 to 11.7 s per returning diagnostic | [audio.jsonl](../evidence/audio.jsonl) |
| HDMI audio streaming through I2S3, four 4,096-byte periods, up to 576,000 frames | host-tested | 50,177 frames and 50 periods in the modeled run | [design](../designs/hdmi-audio-streaming.md), `hdmi-audio-streaming-software` |
| Bluetooth headset voice-recognition capture (CVSD and mSBC segments) | host-tested | 2,090,169 owner instructions per 48,000-byte segment | [design](../designs/bluetooth-voice-recognition.md), `bluetooth-voice-recognition-measure` |
| I2S and native UART owner notification waits | host-tested | modeled quiet I2S/UART rates 1,000 to 0 wakes/s; headset segment client 4 to 0 wakes/s | [audio owner](../designs/dma-audio-owner-events.md), [UART owner](../designs/bluetooth-uart-events.md) |
| Capture buffer and headset state from the unified ledger at admission | host-tested | headset fixture image `.bss` 3,210,688 to 1,905,296 bytes; an EL0 write to the capture buffer passes in QEMU and faults when it is taken for EL1 only | [unified memory](../designs/unified-memory.md) (Device owners), `checks/qemu-os-boot.py`, `checks/os-image-headset.py` |
| External microphone and headset operation | open | none | open work 2 |

## Open work

1. Measure the unguarded DMA ordering margin.
2. Pin session facts for the `audio-i2s` device (audio extent, DMA0 authority) so an OS image can run I2S capture on the board.
3. Qualify external microphone and headset operation, including physical pairing, interoperability and safe shutdown.
4. Keep the generic capture and paced or recorded input services independent of the external recognition application.
5. Make the HDMI audio variants configure on their own, or state what they need: `-DSUNSTONE_HDMI_AUDIO_STREAM=ON` alone stops with `HDMI streaming requires audio and USB`, and `-DSUNSTONE_HDMI_AUDIO_USB=ON` alone with `HDMI audio observation requires the finite audio profile` (cmake/a733-hdmi-application.cmake).

## Evidence

Designs: [HDMI audio streaming](../designs/hdmi-audio-streaming.md) (records in `docs/evidence/hdmi-audio-streaming.jsonl`) and [headset voice recognition](../designs/bluetooth-voice-recognition.md) (records in `docs/evidence/bluetooth-voice-recognition.jsonl`).

Board results are records in `docs/evidence/audio.jsonl`; add one with `tools/evidence.py add`. Earlier prose evidence is in [the historical log](../history/status-audio-20261101.md).

<!-- evidence-table:begin -->
3 records in `docs/evidence/audio.jsonl`; run `tools/evidence.py sync` to regenerate this table.

| Entry or record | Date | Port | Image | Outcome | Verdict | Measurements |
| --- | --- | --- | --- | --- | --- | --- |
| `1793561347028719264-5a2bab37` | 2026-11-01 | 3-3 | `63840ec870d4` | returned | passed | run_total 10.522 s |
| `1793561377196205560-f9163edf` | 2026-11-01 | 3-3 | `63840ec870d4` | returned | passed | run_total 11.743 s |
| `1793561406349236252-f1275fd8` | 2026-11-01 | 3-3 | `63840ec870d4` | returned | passed | run_total 10.963 s |
<!-- evidence-table:end -->
