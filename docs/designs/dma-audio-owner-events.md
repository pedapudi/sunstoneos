# Device owners block on notifications and absolute deadlines

Status: implemented and host-tested for native DMA, I2S and headset-segment
owner waits. The Bluetooth transport still polls at a precise cadence.
Physical interrupt and idle-core qualification remains open.

## DMA0 and I2S0 share one core-0 event-driven owner

DMA0 (`0x04601000`, GIC INTID 143) and I2S0 (`0x02532000`, DMA0 channel 0) share
one straight-line core-0 device owner task (`os-dma` in [apps/os/dma.c](../../apps/os/dma.c)
and [apps/os/audio.c](../../apps/os/audio.c)). Channel 1 serves the RAM-copy
service (`ss_dma_*`). Channel 0 serves I2S0 capture or finite playback.
The [internal loopback image](../i2s.md#internal-playback-check) also
uses channel 2 to receive the transmitted samples.

The owner blocks in `sunstone_deadline_wait_until()` with `OS_NO_DEADLINE_US`
while idle (zero idle timer wakes) and with the earliest active channel transfer
deadline while channel 0 or channel 1 is running. `os_dma0_irq` masks INTID 143
and wakes `os-dma`; active channels do not poll before an interrupt or deadline
expiry. When retiring DMA0, `dma_irq_retire` masks INTID 143 and polls
`GICD_CTLR.RWP` through bounded `os_owner_settle` waits because the GIC
architecture (IHI 0069G, indexed in [the reference index](../reference-index.md#cached-primary-sources))
provides no completion interrupt for distributor propagation.

[The real-owner host check](../../checks/dma-audio-owner.py) runs `apps/os/dma.c`,
`apps/os/audio.c` and `apps/os/capture.c` under ASan/UBSan covering idle wait,
IRQ-driven channel 1 RAM copies, finite and cyclic I2S0 capture, concurrent
channel 0 + channel 1 transfers, fault containment and OS stop quiesce.
[The DMA diagnostic check](../../checks/dma-events.py) verifies the native
`apps/dma-events` consumer, host decoder and public `ss_dma_owner_stats` ABI.

The application can wait for CPU readiness and valid thermal admission through
precise runtime waits. The first CPU-ready publication wakes it. Thermal level
or freshness-cause changes wake it after publication; ordinary freshness
renewals supply no hint. An expired thermal reader rechecks the publication
once to close a refresh racing its counter read. The
[readiness check](../../checks/event-owner-readiness.py) covers both expiry
interleavings and rejects missing or periodic hints.

Secure EL3 opens DMA0 before EL1 starts ([apps/os/dma-open.c](../../apps/os/dma-open.c)),
setting every channel Non-secure and routed to the CPU. The returning
[`dma-events` image](../../apps/dma-events/README.md) exercises physical
DMA0 copies and interrupt delivery without a card boot.

## The headset segment client blocks on publication

The OS headset library and its segment client were retired on 2026-12-13; this section and the next record what they did. A headset is now a Hands-Free peer of the Bluetooth controller service ([HFP](../bluetooth-hfp.md)), which runs on the radio owner and wakes on the UART1 interrupt.

The headset segment client waits on its notification until the admitted session
deadline. A new recognition generation, segment publication and quiesce request
wake it. Its registered deadline certificate covers the idle service window.
The source-counted idle timer rate falls from four wakes per second to zero
before session expiry.

The UART polling profile observes H4 every 1 ms using absolute compares. A
notification ends the wait early without moving the next cadence boundary.
See [the H4 service budget](../uart.md).

The OS headset build requires a UART1 profile with deferred delivery and an
admitted interrupt route. The ISR masks the SPI and wakes the Bluetooth owner.
The owner classifies the UART state, services H4 and rearms the SPI. When the
radio owns the same module, the IRQ wakes its owner and the Bluetooth companion
services the UART in that task. The service budget reserves the time for UART
FIFO fill or receive timeout before the interrupt. See [the UART event design](bluetooth-uart-events.md).

`os_headset_wake_record` contains two consecutive six-counter records in the
DMA format: the segment client, then the standalone Bluetooth owner. The client
counts blocked microseconds and incoming notifications. The transport owner
counts its total waits, wakes and timer expiries. Physical wake rates remain
unmeasured. Physical headset qualification remains open.

The headset check (`checks/os-quiesce-audio-headset.py`, retired with the library; the audio half is now `checks/os-quiesce-audio.py`) retained startup,
segment, shared-module and failure-return cases. It also runs the client and
standalone owner loops with modeled RTOS boundaries. The event cases cover
idle publication, the cadence boundary after an early notification and session
expiry. Scheduler-tick mutations fail. This model supplies Bluetooth segments
and protocol outcomes; it establishes no UART interrupt or radio behavior.
