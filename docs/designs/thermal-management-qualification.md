# Thermal protection qualification and deferred E902 management

**Status.** Five-channel acquisition, the 608 s bare-board soak, and bin-4 intermediate CPU cooling and recovery at a 44 °C passive test trip are board-exercised on ports 3-1 and 3-3 ([status/power-thermal.md](../status/power-thermal.md)). On 3-1, interrupt 71 delivered a hot alarm. Lowered software trips exercised critical shutdown under CPU load, after halt and with both accelerators busy. Production trips, combined switching and E902 suspend remain open.

## Reuse finite acquisition evidence and test hardware protection

Existing board evidence proves five-channel polling, factory calibration, 608 s thermal rise on bare boards, and software passive step/recovery at 44 °C ([thermal.md](../thermal.md), [cpu-return-thermal.md](cpu-return-thermal.md)). The OS runs the vendor trips (90 °C passive, 110 °C critical), while test images can lower CPU critical (`SUNSTONE_THERMAL_TEST_CRITICAL_MC`) or passive trips without raising critical above 110 °C.

Before running new protection images, diff the driver's complete startup, threshold, IRQ acknowledgement, and disable sequences against pinned Linux `sunxi_thermal.c` and A733 manual sections 7.1.6 and 7.1.8 under the 26 MHz normalized reference route.

### One alarm without heating the processor

Writing a limit below ambient did not establish a transition. Use separate
data-ready and hot sources. Keep hardware shutdown limits unchanged.

### Separate thermal data ready from interrupt delivery

Enable CPU-B data ready before starting conversion. On 3-1 it alone
notified the thermal owner before any software interrupt. Acknowledge
the observed flags and verify that the rearmed line stays quiet.

### Cross a fixed alarm threshold during normal work

Disable data ready after the first interrupt. Place the hot comparator
16 codes above the initial temperature (about 1 °C warmer, because codes
decrease as temperature rises). In the [board run](../evidence/thermal-owner-events.jsonl),
2257 and 2221 bracketed 2230. The hot source alone notified the owner.
Restore limits and enables and check rearm. No release event was observed.

### Reviewed critical-trip shutdown

A RAM image sets only the CPU software limit to a fresh positive CPU-B
reading in the target state. The normal comparison and shutdown must
reach EL3 thermal stop `0x6005`, park every secondary core and request
USB recovery with WDT0 disabled. The [board records](../evidence/thermal-owner-events.jsonl)
cover CPU load and the two cases below. Hardware cutoffs stay unchanged.

### Critical shutdown with two outstanding accelerator jobs

On 3-3 the same GPU kick awaited its update and the same NPU fetch
awaited its interrupt on both sides of the comparison. Both completion
markers cleared before the stop. This shows which jobs the drivers
still owned. It cannot establish simultaneous electrical activity.

### Critical shutdown after a completed halt

On 3-1 the application was suspended and clocks had drained. Clear the
first sample flag and wait for a new conversion. Check
`os_stop_snapshot_ready()` on both sides of the comparison to exclude
a trip during the transition into halt.

## Qualify existing top points and transitions after lifecycle acceptance

Both test boards read speed-bin 4, whose default High and optional Low points for CPU-L, CPU-B, DSU, GPU, and NPU are defined in [the two performance modes](../performance-modes.md#the-two-modes). Standalone runs have already verified NPU output parity across two local stops ([npu-lifecycle.md](npu-lifecycle.md#compare-npu-clocks-between-local-stops)), GPU round-trip switching after firmware idle ([gpu-performance.md](gpu-performance.md#bench-comparison)), and CPU thermal stepping under mixed queues ([concurrent-accel.md](concurrent-accel.md#passive-cooling-with-live-queues)).

Remaining qualification must run fixed CPU, GPU, and NPU workloads across combined transitions while verifying output parity, clock and PMIC selector readbacks, thermal sampling coverage, completion, and drain without CPU fallback for either accelerator. Before tightening current operation deadlines, a three-reviewer design panel must set measurable budgets for thermal notification-to-stop, processor drain, voltage settling, and clean return, and compare host MMIO, wakeup, copy, and wait counters before and after.

## Deferred proposal for E902 management firmware and system suspend

SunstoneOS currently excludes the RISC-V E902 management core as a remote writer and implements neither mailbox communication nor system suspend.

- **Ownership conflicts with vendor E902 firmware.** Analysis of vendor SCP firmware (SHA-256 `07e6b97628101963e7944e012948c4bdf721f914bad347acd7dfbde89db42749`, [scp-firmware.md](../vendor-firmware/scp-firmware.md), A733 manual sections 5.2 and 6.1) shows cold startup changes `APBS0`, initializes `S_TWI0` and `PL0`/`PL1`, uses `S_TIMER0`/`1`, uses SRAM A2 (potentially overlapping NPU storage), and writes RTC word `0x0709010c` (SunstoneOS's returning-monitor `TIME` breadcrumb). Launching unmodified vendor firmware inside SunstoneOS would break PMIC bus ownership, clock routes, breadcrumbs, and SRAM isolation.
- **Requirements before adopting E902.** Select source-available firmware or a reviewed OS-interface adaptation that preserves single-owner `S_TWI0` access and excludes remote-core SRAM from application allocations. Replace vendor polling with interrupt-driven delivery on mailbox channel 3 (loopback type `0x61`, up to 11 payload words across the 8-word FIFO), validating payload counts before copying and retaining partial frames on timeout.
- **Suspend and resume prerequisites.** Vendor suspend contains unbounded waits and skips restoring some auto-gating registers while putting DRAM into retention and disabling rails. Staged qualification must pass owned interrupt-driven mailbox loopback first, remote-core idle/wake without rail or DRAM changes second, and a three-reviewer design panel for full suspend/resume (per-stage deadlines, failure retention, wake-source ownership, watchdog recovery, and deterministic RAM pattern verification across wake, preserving both microSD cards) last.

### RTC wake from suspend to RAM remains blocked

The [RTC owner](rtc-rc-alarm.md) holds the 32 kHz clock lease and programs
the alarm. During normal operation, the interrupt controller routes the
alarm to CPU0 as interrupt 228. The [firmware wake path](../vendor-firmware/scp-firmware.md#wakeup-sources)
uses interrupt 24 on the E902. SunstoneOS lacks a way to transfer the alarm
to the E902 and back to CPU0 for acknowledgement. The normal stop path
cancels an armed alarm.

Before entry, stop new work and drain storage and radio transfers, USB
including the console, PCIe bus mastering, audio DMA, camera capture, display
scanout, codecs and accelerator jobs. Any writer without a verified stop
blocks entry. The E902 would need exclusive SRAM for [DRAM interface
state](../vendor-firmware/scp-firmware.md#dram-self-refresh-and-phy-retention)
while both memory channels self-refresh. Before restarting CPU0, the E902
would restore both channels and advance the 24 MHz counter by elapsed RTC
time. The [firmware calculation](../vendor-firmware/scp-firmware.md#resume)
uses whole seconds and cannot preserve subsecond deadlines. Thermal
protection and watchdog coverage during suspend also lack an owner.
Keep [CPU idle](../cpu-power.md) in use.
