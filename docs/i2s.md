# I2S on the 40-pin header and HDMI

I2S0 is the digital-audio controller routed to the 40-pin header.
The integrated OS configures capture and output through the [shared DMA0/I2S0
owner](i2s-stream.md). The pure format planner in
[a733_i2s.c](../drivers/audio/a733_i2s.c) computes receive register settings,
clock divisors, pin choices and DMA access width. Applications can capture
audio or request experimental playback. External clock input, wider TDM
frames and device power transitions remain open. See [audio status](status/audio.md)
for the tested scope.

One application task uses I2S0. For [continuous input](../include/sunstone_audio_stream.h),
call `ss_i2s_capture_start` with a format and ring depth for 4,096-byte periods.
For shorter periods, pass the byte count as the third argument to
`ss_i2s_capture_start_sized`. Use whole DMA bursts of eight sample words.
At 16 kHz with 16-bit mono samples, 160 bytes hold 5 ms of audio. Shorter
periods require more frequent interrupts and reads.

Read a period, use its samples and release it in FIFO order.
If the ring fills, the owner
keeps borrowed samples intact and reports missing frames on the next read.
The two times bracket DMA retirement. They do not measure microphone time.
Stop discards unread samples. Return outstanding loans and wait for stop
to report completion before reusing the channel.

After the last finite capture, call
`ss_capture_close()` to release the samples and their writable headroom.
If it returns 0, wait for capture to finish and retry. A return of 1
allows a new capture format or playback. After `ss_i2s_play_done()` or
`ss_i2s_play_stop()` returns 1, the same task can change the playback
format or reopen capture.

## Finite output

Pass [ss_i2s_submit](../include/sunstone_app.h) a format, PCM pointer,
byte count and `SS_I2S_CLIP`. Supply whole frames, up to 8,176 bytes for
16-bit containers or 8,160 bytes for 32-bit containers. A stereo frame
holds a left sample followed by a right sample. The 16-bit shortcut is
`ss_i2s_play(rate_hz, channels, pcm, bytes)`.
The call copies the samples directly into the reserved DMA pages, so the
caller can reuse its source on return. The submitting task can call
`ss_i2s_wait_until(deadline_us)` to wait for the owner to finish, then
check `ss_i2s_play_done()` for success. The wait uses the same absolute
clock as `ss_wait_until`. It returns 0 on timeout and leaves the transfer
active. It also works for a pending capture or cancellation.

To cancel, call `ss_i2s_play_stop()` from the submitting task. If it
returns 0, wait and call it again. A return of 1 means the channels
are available for another clip. A cancelled clip reports −1 through
`ss_i2s_play_done()`. Samples already sent cannot be recalled. Runs
have gaps between them.

The [owner](../apps/os/audio.c) sends whole eight-word bursts on DMA0
channel 0, leaving channel 1 available for RAM copies. The driver pads the
last burst with zeros and adds a silent burst so the last data frame clears
the serializer. Both the DMA byte count and the expected frame count include
this silence. DMA queue end confirms descriptor transfer (A733 User Manual
§13.1.4.3). A short clip can fit in the FIFO before the first clock. The
owner rejects underrun or overrun through queue end, even on a delayed IRQ.

The manual describes TXCNT as a count of writes into the FIFO (§17.1.8.11).
[Internal loopback measurements](evidence/audio.jsonl) indicate that TXCNT
advances once per frame, even after the FIFO empties. Each stereo frame
takes two FIFO words.

At queue end, the remaining frames must fit in the 128-word FIFO and
one frame in flight. The owner allows time for this maximum of 65 stereo
or 129 mono frames. It then requires 128 free words, a frame count at
least as large as the submitted frame count including silence, and no
overrun. Underrun during this drain can indicate the end of silence.
A successful `ss_i2s_play_done` also
requires DMA retirement. External timing and the last data frame on PB7
still need a logic analyzer.

## HDMI output

Start HDMI video on a monitor that advertises 48 kHz stereo 16-bit PCM.
After reading the modes, check `ss_display_info.edid_lpcm48_stereo`.
Call [`ss_hdmi_audio_reserve(bytes, part, &pcm)`](../include/sunstone_audio_stream.h)
for each clip or period. Fill the slot with interleaved left and right
signed 16-bit little-endian samples. Use the same commit, wait, completion
and stop calls as for header playback. The two outputs share DMA0 channel 0.

The display service holds the video mode during playback. Frame flips can
continue. The sampler uses automatic clock regeneration at both nominal
pixel rates, 74.25 and 148.5 MHz. The audio owner checks the connection
and clock lock when it services playback. If the owner detects sink refusal
or loss, `ss_i2s_wait_until()` and `ss_i2s_play_done()` return −1. Stop
playback before changing the mode or retrying. Successful completion
confirms DMA retirement and an empty I2S3 FIFO. A receiver must verify the
last frame and audible output.

The [display test](../apps/display-test/main.c) plays a raw, headerless
recording with `--input pcm=PATH`. Supply 48 kHz stereo S16LE. The app
keeps the final colour bars on screen while it streams the file through
the two playback slots. Omit the file for video alone. The `DISPLAY2`
report gives the number of stereo frames queued in `audio_frames`.
`audio_status` is 1 after drain, 0 if skipped or −1 on failure.

## Continuous playback

Use [`ss_i2s_play_reserve`](../include/sunstone_audio_stream.h) to fill a free
DMA slot directly. Fill the requested byte count and commit it or cancel the
reservation before waiting. Commit, cancel and stop invalidate the pointer.
A late refill can fail if the preceding period has already finished. Stop
before restarting. Use `ss_i2s_submit` to copy an existing buffer instead.

Call `ss_i2s_submit(&format, pcm, bytes, SS_I2S_PERIOD)` with a multiple of
eight sample words. Each page reserves space for a silent burst, leaving
up to 2,040 words at 16 bits or 1,016 words at 32 bits. Choose a period long
enough for the producer to refill the other page before DMA completes.
The first submission sets the format and period size and starts playback.
Submit a second period immediately. Each call returns 1 after copying the
samples, 0 if busy or −1 on failure. Reuse the source on return. When both
pages are full, call `ss_i2s_wait_until` for space, then submit the next
period.

Use `SS_I2S_LAST` for the final period. Supply one or more whole frames up
to the chosen period size. The 16-bit shortcuts `ss_i2s_write` and
`ss_i2s_write_last` use 1,024 words per period and allow a shorter last
period. The OS pads the last burst and appends eight silent words
as for a clip. After the call returns 1, use `ss_i2s_wait_until` to wait
for the drain. A return of 1 from `ss_i2s_play_done` means the stream
finished and the next run can start.

To discard pending audio, call `ss_i2s_play_stop` as for a clip. Wait
for a return of 1 from the stop call before restarting.

Each period occupies one of two DMA pages. The owner keeps the serializer
running while it switches pages at DMA queue end. It releases the old page
only after DMA goes idle and the next transfer starts. No silence separates
periods. The FIFO must cover the interrupt and rearm time. A hardware
underrun faults the audio service. If the producer misses a refill,
the owner stops the run and `ss_i2s_play_done` returns −1. Acknowledge
the stop before restarting.

## Internal playback check

The [loopback application](../apps/i2s-loopback/main.c) sends signed 16-bit
samples at 16 kHz by default. The image disables the pin muxes on PB5 and PB6, PB7 during
playback and PB8 during capture. Playback connects DOUT0 to DIN0 inside I2S0 using LOOP (A733 User Manual §17.1.8.1). DMA0 channel 2
captures a padded clip or four stream periods in the unused half of the
playback allocation. The owner arms receive before transmit and enables
both directions together. It stops receive at queue end and retires both
channels before publishing the capture.

Build [the OS image](os-image.md#build-an-os-image) with
`-DSUNSTONE_APPLICATION=i2s-loopback` and target
`sunstone-a733-os-i2s-loopback`. Without inputs the application sends
4,088 mono samples and eight silent words in one 8,192-byte transfer.
Supply `--input stereo=PATH` with a one-byte file
to cancel and restart with 257 stereo frames per clip. The application
checks for the file by name. Confirm that [the decoder](../apps/i2s-loopback/host.py) reports
`channels` as 2 for a stereo run. The 24 MHz counter measures request
through completion, including setup, drain and task wake.

Supply a one-byte file with `--input stream=PATH` to cancel during the
second period and restart with sample 1 in place of 12,345. Check for
four periods, zero mismatches and the requested channel count.

- With `stream` alone, the application compares 4,096 mono samples with
  the integers 1 through 4,096. The eight silent words fall outside the
  receive window. [Mono loopback evidence](evidence/audio.jsonl) includes
  the final sample and drain (record `1798002697794311735-65b784d5`).
- With both `stream` and `stereo`, the app first receives one 4,096-byte
  mono period and calls `ss_capture_close()`. The disabled input has no
  specified sample values. The [capture and playback record](evidence/audio.jsonl)
  is `1798006619168099515-21089f6b`. The timer covers playback alone.
  Stereo playback sends three periods of 512 frames and a final 505 frames. Left samples are positive odd numbers
  and right samples are negative even numbers, from (1, −2) through
  (4081, −4082). Six padding words and eight silent words fill the
  receive window. Check for `silent` equal to 14. See [stereo loopback
  evidence](evidence/audio.jsonl), record `1798004993082480735-2ed0246e`.
- Add a third one-byte file with `--input 44100=PATH` to switch from
  16 kHz mono capture to 44.1 kHz stereo playback. Check the playback
  timer as well as the samples. On port 3-3, cancellation, restart and
  drain took 1,401,903 ticks (58.4 ms). At 16 kHz the four restarted
  periods alone would take 128 ms. [Audio evidence](evidence/audio.jsonl)
  records this run as `1798063947231156289-c37868f0`.

At queue end the decoder allows up to one FIFO and one frame in flight.
TXCNT must lie between 3,975 and 4,104 for mono or 1,983 and 2,048 for
stereo. At drain it must reach at least 4,104 or 2,048 respectively
with the FIFO empty. The drain check allows underrun after a clean queue
end because the clock continues with an empty FIFO. The two readings
cannot establish when the underrun occurred.

Each stereo clip ends one frame into a new DMA burst. The check compares
514 sample words in FIFO order, then six padding words and eight silent
words (528 words, 264 frames). Positive left samples and negative right samples advance by
different steps. Any swapped slots, initial idle words or missing tail
words fail the stereo check. Mono permits initial idle words if at least
one silent word follows the final sample.

During a stereo clip, DMA0 channel 1 copies the 1,028-byte pattern between its
reserved pages. The application requests playback before opening the copy
channel. The owner handles one copy command and services audio before it
can accept the next command. This puts the copy submission after audio
startup. The application compares every copied byte and checks that
playback is pending. At queue end at least 199 stereo frames must have
started. Allowing for the first frame in flight leaves 198 intervals at
16 kHz. A copy observed within those intervals (fewer than 297,000 ticks
from the playback request) establishes overlap. Individual bus transfers
may still occur in sequence.

The application requests cancellation within that same interval. It
requires a pending stop, waits for retirement and checks that the clip
did not report successful playback. The second clip changes the first
left sample from 12,345 to 1. The reported queue, drain and received
samples describe this second clip. The elapsed time includes both clips.

The vendor I2S driver disables the transmit DMA request, flushes the FIFO
and waits before disabling TX to limit audible pops. SunstoneOS cancels
by disabling the request and serializer and stopping DMA, then flushes
both FIFOs and clears the counters before the next internal transfer.
DMA0 uses the pause, disable and resume order of `sun6i_dma_terminate_all`
in `sunxi-dma.c`. The owner also masks each channel interrupt, checks idle
and clears pending status before restoring the descriptor. The internal
test cannot establish audible behavior at a speaker.

The diagnostic runs the same transmit checks as ordinary playback.
It records TXCNT, ISTA and FSTA at queue end and drain. The registers
can change between reads. The decoder subtracts free FIFO words from
128 to report occupancy in sample words. If the transmit count fails a
driver check, the high byte of the audio fault value identifies queue end
(`0x11`) or drain (`0x12`). The low 24 bits hold the observed TXCNT.
The [owner model](../checks/dma-audio-owner.py)
covers delayed interrupts, short counts, underrun, corrupted data or
silence and missing receive completion.

## Internal loopback measures DMA period handling

A733 User Manual §17.1.8.1 defines the I2S control word's LOOP bit, which
connects the serial transmit and receive paths inside the controller. The
board diagnostic opened both DMA directions, set LOOP after format setup,
then started receive before transmit. It checked the received sequence against
the transmit pattern after alignment and verified DMA drain before returning.
That fixed 16 kHz mono profile exercised the internal serial path. The
separate OS capture fixture exercised a pulled-low header input. Both runs
leave external signal fidelity open. [Board evidence](evidence/audio.jsonl).

## The source defines the external route and its conflicts

The [board wiring record](board-wiring.md) identifies schematic sheets 14 and 18.
The pinned device tree assigns I2S0 registers at `0x02532000`, a `0xa0`-byte
window, and DMA0 request 3 for receive and transmit. The RX and TX FIFOs are at offsets
`0x10` and `0x20`. The pin controller assigns function 3 to each selected pin below.
The schematic establishes the routes. Electrical operation remains unqualified.

| Signal | Header pin | SoC pin | Ownership |
| --- | --- | --- | --- |
| Bit clock, BCLK | 12 | PB5 | Required output |
| Frame clock, LRCK | 35 | PB6 | Required output |
| Data input, DIN0 | 38 | PB8 | Required input for capture |
| Data output, DOUT0 | 40 | PB7 | Required output for playback |
| Master clock, MCLK | 7 | PB4 | Optional output, disabled in the OS receive profile |

The receive owner leases PB5, PB6 and PB8 with no pull and leaves PB4 and PB7
unselected. PB7 can provide DOUT0 at function 3 or DIN1 at function 4.
Alternate functions on these pins include SPI2, PWM, LCD, trace, TWI1 and OWA.
A microphone binding must confirm the voltage, drive and pull settings against
the accessory and the board.

The Bluetooth module has a separate I2S1 PCM route at `0x02533000` using DMA
request 4. That route needs its own pin, clock and DMA binding. The OS Hands-Free
gateway carries SCO/eSCO data through HCI over UART1.
[HFP interface](bluetooth-hfp.md)

## Formats separate wire timing from stored sample meaning

`a733_i2s_plan` checks a requested format without I/O and leaves its output
unchanged on refusal. It supports 16-bit or 32-bit containers and wire slots
with the container width at most the slot width. The OS owner fixes two
32-bit wire slots, uses slot 0 for mono and both slots in order for stereo.
The application can select either container width. Normal polarity, MSB-first
order and the I2S one-bit data delay are fixed.

The module clock must be a known, stable platform lease. The bit clock is
`rate_hz × 2 × slot_bits`. Both bit-clock and optional MCLK divisions must be
exact integer divisions supported by the controller. Supported divisors are
1, 2, 4, 6, 8, 12, 16, 24, 32, 48, 64, 96, 128, 176, and 192. The owner admits
8, 12, 16, 24, 32, 48, 64, 96 and 192 kHz from AUDIO1. AUDIO0 supplies
11.025, 22.05, 44.1, 88.2 and 176.4 kHz. External timing remains unverified.

For example, a leased 24.576 MHz module clock produces 16 kHz audio with two
32-bit slots at a 1.024 MHz bit clock, using divisor 24. The planner can compute optional 12.288 MHz
MCLK using divisor 2. The OS owner keeps MCLK disabled.

| Sample container | FIFO and DMA configuration | Stored result |
| --- | --- | --- |
| 16 bits | Sample-resolution code 3, RXOM 1, two-byte accesses | Raw 16-bit word, little-endian memory |
| 32 bits | Sample-resolution code 7, RXOM 1, four-byte accesses | Raw 32-bit word, little-endian memory |

The driver performs no arithmetic conversion or implicit sign extension.
A signed microphone sample uses the sensor's two's-complement convention.
Set `ss_audio_format.bits` to the container width. Set `valid_bits` to
the number of meaningful high bits, or zero for the whole word. Capture and
playback transfer the entire container, including the low padding bits.
For a microphone with 24 MSB-aligned bits, use `bits=32` and `valid_bits=24`.

If the selected microphone specifies MSB-aligned 24-bit data, valid sample bits
occupy bits 31–8; bits 7–0 follow that sensor's padding contract. The application
must discard those padding bits and sign-extend bit 23 of the remaining value.
For an unsigned raw word `u`, a portable signed conversion is
`(int32_t)((u >> 8) ^ 0x800000u) - 0x800000`.
That interpretation requires confirmation from the sensor data sheet and a
physical capture. No selected microphone currently establishes its alignment,
padding, channel strap, startup time, or valid sample rate.

## Platform clock facts guide the binding

Both audio PLLs use the normalized 24 MHz reference. AUDIO1 supplies
614.4 MHz through DIV5. I2S0 divides this by 25 for 24.576 MHz. AUDIO0
uses the [board clock table](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/clk/sunxi-ng/ccu-sun60iw2.c#L337-L360)
and sigma-delta modulation to supply 90.3168 MHz. I2S0 divides it by four
for 22.5792 MHz. The [clock owner](clock-leases.md#audio-publication-preserves-ownership-through-pll-startup)
keeps each parent stable after first use until shutdown. A rate change within
a family only requires a new bit-clock divider.

## Focused evidence

The [shared owner check](../checks/dma-audio-owner.py) models the current finite
and cyclic receive paths, finite and streaming output, DMA contention, cache operations, drain and fault
handling. The [image check](../checks/os-image-audio.py) compares the admitted
rates with the pinned source and checks the linked state allocation.
The [archived check record](evidence/i2s.jsonl) preserves measurements for
the removed driver and tests. Physical FIFO continuity and sample alignment
still require a known external input.

## Pinned source provenance

The implementation uses register and routing facts from board-kernel revision
`2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`. Downloaded source remains outside Git.
The original license notices of the sources stay in the external cache.

| Source | Relevant facts | SHA-256 |
| --- | --- | --- |
| [Audio controller](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/sound/platform/snd_sunxi_i2s.c) | Generic 16-slot compatible profile; format, RX mapping, FIFO preparation, start/stop, burst 8 | `d3446ec1e11a3fd69d53161f5612a0155e43391ee14569f1fecf942d7daec3a3` |
| [Register definitions](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/sound/platform/snd_sunxi_i2s.h) | Offsets and field positions | `f5eeda49997321150059b1c87cb016c7e2f3ed2e68a9c0abe3d0f5349b9b2a02` |
| [A733 clock setup](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/sound/platform/platforms/snd_sun60iw2_i2s.c) | Shared parents, module clock and reset dependencies | `0dc8d0c0912fced3dac450ffd98f5694bf0146e7608c922e6a562e6e7ed795d5` |
| [PCM DMA configuration](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/bsp/drivers/sound/common/snd_sunxi_pcm.c) | Matching source/destination bus width | `ce06fa49f38ccba2185030754548a41420e1e82ddc36e9ff326fc694a5cd64d6` |
| [PCM DMA width helper](https://github.com/orangepi-xunlong/linux-orangepi/blob/2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f/sound/core/pcm_dmaengine.c) | 16-bit containers use two bytes; 32-bit containers use four | `017b8aca7246ffdf786f9e20a38f3e9c2b62f1f6115cfc6e23d20052ba999620` |

Board routing, request IDs, alternate pin functions, and CCU offsets come from
`arch/arm64/boot/dts/allwinner/sun60iw2p1.dtsi`, `bsp/drivers/pinctrl/pinctrl-sun60iw2.c`,
and `bsp/drivers/clk/sunxi-ng/ccu-sun60iw2.c` at the same revision. The cached
source manifest records downloaded input identities. Schematic provenance is
maintained in the [board wiring record](board-wiring.md).
