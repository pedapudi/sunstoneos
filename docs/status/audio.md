# Audio

The integrated OS provides finite and continuous Inter-IC Sound 0 (I2S0) header
capture, experimental finite and continuous I2S0 output, immediate or paced
pulse-code modulation (PCM) replay, and Bluetooth Hands-Free Profile (HFP)
audio. The board has no built-in microphone, and no external I2S microphone is
attached. I2S1 Bluetooth PCM has no OS service. High-Definition Multimedia
Interface (HDMI) playback over I2S3 is experimental.
[Board wiring](../board-wiring.md) · [I2S0 interface](../i2s.md)

## Capabilities

| Path | Evidence and limits |
| --- | --- |
| [Borrowed I2S periods](../../include/sunstone_audio_stream.h) | The [host owner model](../../checks/dma-audio-owner.c) covers retained capture loans, lost frames, direct fill of Direct Memory Access (DMA) playback slots, and late commit after stop. External timing remains open. |
| [USB input](usb.md) | The [microphone API](../../include/sunstone_usb_mic.h) exposes one signed mono stream at a supported rate. Host models only. |
| I2S0 finite and cyclic receive in the integrated OS | The host model exercises the shared DMA0/I2S0 owner, concurrent RAM copies, period delivery, cancellation, and overrun. It verifies rollback after partial clock setup and failed DMA submission, including a cyclic failure after enable. A channel that ignores disable fails shutdown after a 10 ms drain timeout in the model. Port 3-3 completed one 2,048-frame mono receive with the pads disabled, closed it, and reused DMA0 channel 0 for stereo playback. External samples and cyclic operation still need physical checks. [Owner check](../../checks/dma-audio-owner.py) · [Image check](../../checks/os-image-audio.py) |
| I2S0 finite output | Applications submit whole mono or stereo frames and can reuse the source buffer immediately. The host model switches from 16-bit stereo playback to mono capture with 24 valid bits per 32-bit word, then submits 256-word playback periods. On port 3-3, [internal loopback](../i2s.md#internal-playback-check) verified the full 8,176-byte mono payload, 4,096-byte clips in both modes, and 257 stereo frames followed by 14 silent words at 16 kHz. The [owner model](../../checks/dma-audio-owner.py) covers source reuse, a single frame, cancellation before and after startup, restart, and failed drain. With the pins disabled, port 3-3 also verified a concurrent DMA0 copy, cancellation during playback, and immediate restart with a different first sample. Header timing and audible output remain open. [Audio records](../evidence/audio.jsonl) |
| I2S0 continuous output | At 16 kHz, [internal loopback on port 3-3](../i2s.md#internal-playback-check) verified cancellation, restart, and first-in, first-out (FIFO) buffer drain for 4,096 mono samples and 2,041 stereo frames. Switching from 16 kHz mono receive to 44.1 kHz stereo playback also delivered all 2,041 frames and the expected 14 silent words. Status flags were clear at queue end and showed underrun at drain. Underrun onset and header timing remain unverified. |
| I2S0 internal loopback on port 3-3 | A standalone board diagnostic copied 72 receive periods across three 16 kHz mono, 32-bit rounds and exercised cyclic cancellation, drain, and raw-ring overrun while the controller routed its transmit pattern internally. [Audio evidence](../evidence/audio.jsonl) |
| I2S0 biased header input on port 3-3 | A returning OS fixture captured 8,192 zero samples in four 4,096-byte periods at 16 kHz mono. Open took 738 µs and capture through stop took 514.143 ms for 512 ms of nominal audio. The fixture drained DMA0 and returned to ROM. The pull-down on the empty input supplied defined silence. [Audio evidence](../evidence/audio.jsonl) |
| Application PCM replay | An application can replay recorded PCM from memory at the original sample rate while I2S capture stays open. Host checks model the I2S device. This lets the OS run the external speech recognizer on recorded 16 kHz mono input while microphone hardware is absent. [Replay check](../../checks/os-audio-replay.py) · [Replay API](../../include/sunstone_replay.h) |
| Bluetooth HFP over controller HCI | The Audio Gateway delivers 8 kHz Continuously Variable Slope Delta (CVSD) PCM or decodes modified Sub-Band Codec (mSBC) frames to 16 kHz PCM over the radio owner's Host Controller Interface (HCI) path on Universal Asynchronous Receiver-Transmitter 1 (UART1). With an emulated Hands-Free peer on port 3-1, board runs received 512 contiguous tone samples at 8 kHz and two 1,024-sample tone captures at 16 kHz with voice activation. Reconnect and disconnect were also exercised with that peer. Acoustic input, physical headset interoperability, and uplink playback remain unqualified. [HFP interface](../bluetooth-hfp.md) · [Board evidence](../evidence/bluetooth-voice-recognition.jsonl) |
| Bluetooth module PCM over I2S1 | The schematic connects the wireless module's PCM pins to I2S1. That route requires a native clock, pin, and DMA binding and its own physical qualification. HFP currently carries audio over UART1. [Board wiring](../board-wiring.md) |
| HDMI audio over I2S3 | The [audio service](../i2s.md#hdmi-output) supports 48 kHz stereo signed 16-bit little-endian (S16LE) PCM through DMA0 request 6. The [host model](../../checks/dma-audio-owner.c) covers sink refusal, two playback periods, FIFO drain, unplug, and reuse of the channel for header playback. Only the submitting task can stop playback on either route. Serializer drain and physical sink audio remain unqualified. [Route sources](../hdmi-audio-sources.json) |

In the host model, the audio owner switched from 48 kHz stereo playback
(24.576 MHz clock family) to 44.1 kHz capture with 24 valid bits in a 32-bit
container (22.5792 MHz clock family), then back to the first clock family. The
[rate check](../../checks/i2s-rates-reference.py) verifies both sets of clock
divisors against the pinned vendor tables. Clock timing at the header pins
remains unmeasured.

## Open work

1. Qualify finite capture and shutdown through the current shared owner with a
   known header input signal. Measure continuity across DMA periods and
   exercise error return while DMA0 channel 1 is active. For cyclic receive,
   measure the hardware margin between DMA completion visibility and buffer
   reuse before enabling cyclic mode on the board.
2. Select an I2S microphone compatible with the board's signal levels, two
   32-bit wire slots, clock outputs, and slot selection. Confirm sample
   alignment and startup time, then capture a known nonzero signal and verify
   its PCM format and frequency. A microphone with 24 valid bits requires a
   validated conversion if the application needs 16 kHz mono signed 16-bit PCM
   ([I2S0 wiring and formats](../i2s.md)).
3. Qualify a physical Bluetooth headset through pairing, voice activation,
   capture, and disconnect. Verify the negotiated sample rate, loss reporting,
   recognizable microphone input, and clean shutdown. Exercise the external
   recognizer through the application binary interface (ABI) with replay before
   comparing live microphone results.
4. Check the first and last PCM words on PB7 against the bit clock (BCLK) and
   left-right frame clock (LRCK). Verify slot order, trailing silence, and
   shutdown before qualifying header playback. For HDMI, compare a sink
   recording against the submitted samples, including the last frame, and check
   continuous playback and unplug during a transfer.

## Evidence

[I2S0 board runs](../evidence/audio.jsonl) record the input, image, scope, and
return for each result.
