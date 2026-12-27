# Device owners block on notifications and absolute deadlines

Implemented and host-tested for native Direct Memory Access 0 (DMA0), Inter-IC
Sound (I2S), and CPU/thermal readiness waits. Physical DMA0 interrupt transfers
and idle-second checks have board evidence in
[docs/evidence/memory-dma.jsonl](../evidence/memory-dma.jsonl), while hardware
idle-core residency and external audio timing remain open.

## DMA0 and I2S0 share one core-0 event-driven owner

DMA0 (`0x04601000`, Generic Interrupt Controller interrupt `INTID 143`), I2S0
(`0x02532000`, DMA0 request 3), and HDMI I2S3 (`0x02535000`, DMA0 request 6)
share one straight-line device owner task (`os-dma`) pinned to core 0 in
[apps/os/dma.c](../../apps/os/dma.c) and
[apps/os/audio.c](../../apps/os/audio.c). DMA0 channel 0 serves I2S0 capture,
finite or continuous I2S0 playback, and HDMI I2S3 playback. DMA0 channel 1
serves the 4 KiB RAM-to-RAM copy service (`ss_dma_*` in
[include/sunstone_dma.h](../../include/sunstone_dma.h)). The
[internal loopback image](../i2s.md#internal-playback-check) also uses DMA0
channel 2 to capture transmitted samples inside I2S0.

The owner runs an event loop with zero polling while idle. When neither
channel is active, `dma_task_once` calls `sunstone_deadline_wait_until()` with
`OS_NO_DEADLINE_US` so the task sleeps indefinitely without timer wakeups. When
channel 0 or channel 1 has an active transfer, `os-dma` unmasks `INTID 143` and
sleeps until the earliest active channel deadline (500 ms for a RAM copy, or
the computed audio period budget). The interrupt service routine `os_dma0_irq`
touches no DMA0 registers. Inside a critical section, it masks `INTID 143` at
the Generic Interrupt Controller Distributor (GICD) via `gicv3_spi_mask`,
latches `dma.irq_pending`, increments `dma.stats.irqs`, and notifies `os-dma`
from the interrupt handler. `os-dma` then inspects channel pending registers,
handles completions or faults, and rearms `INTID 143` only if at least one
channel stays active.

When retiring DMA0 during shutdown or fault containment, `dma_irq_retire`
disarms `INTID 143` and polls `gicv3_spi_masked(&dma_line)` up to 100 times
with 10 µs sleeps (`os_owner_sleep_us(10)`). This bounded poll is required
because the GICv3 architecture (IHI 0069G, indexed in
[the reference index](../reference-index.md#cached-primary-sources)) provides
no completion interrupt for distributor register write propagation
(`GICD_CTLR.RWP`). After masking propagates, `dma_irq_retire` clears pending
state in `GICD_ICPENDR` (`+0x280`) and verifies that both pending (`+0x200`)
and active (`+0x300`) bits for `INTID 143` are clear.

The [real-owner host check](../../checks/dma-audio-owner.py) compiles and runs
`apps/os/dma.c`, `apps/os/audio.c`, and `apps/os/capture.c` under
AddressSanitizer and UndefinedBehaviorSanitizer. It verifies indefinite idle
waits, interrupt-driven channel 1 RAM copies, finite and cyclic I2S0 capture,
finite and continuous playback, HDMI output, concurrent channel 0 and channel 1
transfers, fault containment, and OS stop quiesce. The
[DMA diagnostic check](../../checks/dma-events.py) verifies the native
`apps/dma-events` application, its host decoder, and the public
`ss_dma_owner_stats` application binary interface (ABI) layout.

An application can also wait on CPU readiness and thermal admission without
polling. The CPU clock owner wakes the application task once on its first
readiness publication. The thermal owner wakes it when the thermal level or
freshness cause changes, while ordinary periodic freshness renewals emit no
wake hint. If an application reads an expired thermal state,
`os_thermal_throttled` rechecks the atomic publication once to close the race
against a concurrent refresh. The [CPU owner check](../../checks/os-cpu-clock-owner.py)
verifies the startup wake on success and refusal. The [thermal owner
check](../../checks/os-thermal-cadence.py) exercises both expiry interleavings
and checks that ordinary refreshes stay quiet.

Secure Exception Level 3 (EL3) opens DMA0 before EL1 starts
([apps/os/dma-open.c](../../apps/os/dma-open.c)), resetting the controller,
marking all 16 channels Non-secure, routing all channels to the CPU, and
configuring auto-gating. The returning
[`dma-events` image](../../apps/dma-events/README.md) exercises physical DMA0
copies, one quiet idle second with zero wakes or interrupts, and clean channel
retirement in RAM without touching storage.

## Bluetooth headset audio wakes on UART1 interrupts

Bluetooth headset audio runs as a Hands-Free Profile (HFP) Audio Gateway inside
the shared radio owner ([apps/os/bluetooth.c](../../apps/os/bluetooth.c) and
[apps/os/bluetooth-classic-hfp.c](../../apps/os/bluetooth-classic-hfp.c)). The radio owner blocks on Universal
Asynchronous Receiver-Transmitter 1 (UART1) interrupts (`INTID 35`), software
work notifications, and the earliest active protocol deadline. See
[bluetooth-uart-events.md](bluetooth-uart-events.md) for the UART1 deferred
interrupt design and [bluetooth-hfp.md](../bluetooth-hfp.md) for the HFP
gateway interface.
