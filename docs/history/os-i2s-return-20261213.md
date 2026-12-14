# Returning OS capture on I2S0

*Dated record. This design was retired on 2026-12-13, when the session was removed; it is kept as it stood because the runs in [docs/evidence/audio.jsonl](../evidence/audio.jsonl) cite it.*

The `audio-returning` fixture uses `ss_capture_open` and `ss_capture` in a
finite, storage-free OS session that returns through the normal ROM path.
The session builder selects it with `--device audio-i2s --device-profile
audio-i2s --clock-grant`. It takes the capture length and DMA owner from the
linked image and binds the audio extent to its build identity. The Secure
handoff uses the live session lease after the runner reseeds the template.

## Vendor sequence and OS handoff

The A733 User Manual sections 4.1.6.84, 4.1.6.85 and 13.1.7 describe the
DMA0 MBUS and bus gates, reset, channel security, global busy status and
CPU/MCU IRQ routing. The standalone returning I2S diagnostic (`apps/i2s/probe-platform.c`, removed)
opens the gated controller at Secure EL3, waits for idle, configures and reads
back its Nonsecure channels, and restores the original state after DMA and
interrupt drain. [Vendor BL31](../designs/gpu-vendor-default.md) writes the same security
register on cold boot when the controller is live. Its write is skipped when
the initial clock gate is closed. That conditional write is insufficient to
hand off a fresh FEL DMA0 controller.

The integrated image uses the same address and ordering for its single RX
channel. It checks that DMA0 and I2S0 start with both leaf gates closed and
reset asserted, that the E902 is excluded and that INTID 143 is disabled,
inactive and unpended. It verifies the audio PLL and all its module consumers
are off before enabling the two AUDIO1 output gates and selecting No-Auto
mode, in the order that manual section 4.1.4.6 specifies. The existing audio
parent observes effective output gates after enabling its PLL. Returning EL3
admission already binds the image and typed session, and boot checks the
host-armed watchdog before the first device operation.

After the 20 µs DMA0 reset hold, EL3 releases reset, opens the bus and MBUS
leaf gates and verifies an empty controller. It sets and reads back the
Nonsecure bit for channel 0, preserving the other security bits. It selects
CPU delivery for that channel, masks MCU delivery and enables the vendor DMA
automatic-gating setting. EL1 adopts those exact live values and uses the
normal data and descriptor allocations. [DMA startup](../dma-startup.md)
keeps the Secure register outside the EL1 MMIO allowlist. EL1 I2S transfers
through that allocation exercise the DMA memory path. A host session or an
idle-register snapshot cannot establish that access.

When the client stops, the audio owner disables FIFO DMA requests, cancels
and drains DMA, reaps the stream, closes it and retires its worker and clock
parent. The existing pin and module owners restore their inherited fields.
The success-only Secure return checks I2S module and bus restoration, PLL
retirement, INTID 143 and DMA channel and FIFO idle before restoring the
AUDIO1 gate policy, DMA security, routes, automatic gating and leaf clocks.
The CPU return restores the distributor's inherited SPI configuration. A
refused or uncertain access leaves the host-armed watchdog in control.

## Application capture boundary

The ledger reserves the granted frame extent before it exports the
application's mappings. The extent holds up to two 16-bit channels with
period padding and 64 writable headroom bytes. The application posts format
and sequence values, waits for the open reply and receives a completion
notification after stop and drain. The EL1 audio owner validates the format,
uses its private buffer bounds and DMA state, and publishes the completed PCM.
The application reads that same PCM allocation. The owner writes each DMA
period there once. Its progress counters and DMA descriptors remain private.

## Fixture measurement

The fixture captures 8192 signed 16-bit mono samples at 16 kHz. Its four
4,096-byte DMA periods each represent 128 ms of I2S traffic. The expected
payload duration is 512 ms. The DMA interrupt advances the audio owner. The
application waits under an absolute deadline until the owner publishes the
completed capture. Its output records open and capture-through-stop durations,
frames, observed application wakes and nonzero samples.

With the board header empty, an internal pull-down on PB8 gives a known
zero input without driving a wire or adding an I2S transmit stream. The
fixture exercises the I2S receive clocking, FIFO, DMA descriptors and buffers,
completion notifications, PCM delivery and retirement. It measures neither
microphone fidelity nor external wire timing. The separate [I2S loopback
probe](i2s-application-20261213.md) covers changing sample values and duplex DMA.

`checks/os-audio-return.py` runs nominal and refused Secure setup and restore
against modeled registers. It packs the real image's session, admits it with
the image's host harness, verifies ordinary lease reseeding and checks that
altering authority fields refuses admission.
