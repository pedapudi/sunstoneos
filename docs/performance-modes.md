# Performance modes

The OS performance service ([apps/os/perf.c](../apps/os/perf.c),
[drivers/power/a733_perf_mode.c](../drivers/power/a733_perf_mode.c)) selects
vendor operating points for the CPU clusters, the DynamIQ Shared Unit (DSU,
which holds the L3 cache), the live GPU, and the locally stopped NPU. **High**
is the default and selects the highest vendor operating point for the chip's
speed bin. **Low** selects the fastest vendor point at the lowest vendor
voltage (800 mV). Thermal limits always override either selection.

Every OS image links the service and enables it automatically on chips whose
speed bin has a table entry (`os_cpu_perf_modes` in `apps/os/cpu.c`). Separate
board runs on bin 4 switched the live [GPU](designs/gpu-performance.md#bench-comparison)
and locally stopped [NPU](designs/npu-lifecycle.md#compare-npu-clocks-between-local-stops)
between High and Low and back. [Combined switching during recognition](board-runbooks/performance-modes.md)
and physical recovery from an interrupted switch remain open. For engine
architecture and DSU derivation, see [designs/performance-modes.md](designs/performance-modes.md).

## The two modes

An operating point pairs a clock frequency with its vendor supply voltage. The
table below lists the points for speed bin `vf0400` (SID code 4, present on
both development boards). The DSU follows CPU-L and CPU-B automatically by the
vendor `dsufreq` rule and cannot be selected independently.

| Block | High (default) | Low | Supply rail |
| --- | --- | --- | --- |
| Cortex-A55 cluster (CPU-L) | 1794 MHz, 1000 mV | 1196 MHz, 800 mV | `DCDC5` |
| Cortex-A76 cluster (CPU-B) | 2002 MHz, 1050 mV | 1404 MHz, 800 mV | `DCDC3` |
| DSU (L3 cache and snoop unit) | 1274 MHz, 1000 mV | 910 MHz, 800 mV | `DCDC5` |
| GPU | 1008 MHz, 960 mV | 600 MHz, 800 mV | `DCDC4` |
| NPU | 852 MHz, 800 mV | 492 MHz, 800 mV | `DCDC2` |

Only speed bin `vf0400` has a performance-mode entry. Other binned chips use
the standalone [CPU clock startup path](cpu-clock.md#the-speed-bin-bounds-the-operating-points)
without runtime mode switching.

## Boot behavior and host switching

At boot on bin 4, the service waits up to 500 ms for all five thermal sensors
to publish valid readings at NORMAL, reads back all blocks, and switches the
CPU domains to High. If admission stays blocked past 500 ms, the service enters
command handling without issuing the boot switch. The GPU and NPU select their
High startup points independently when opened.

Runtime commands use USB0 operation 8 ([apps/os/perf.h](../apps/os/perf.h),
[OS service](os-image.md#performance-mode-service-usb0-operation-8)). Requests
support `REPORT` (0), `READ` (1), and `SWITCH` (2, specifying boot epoch,
mode, and block bitmask) and return a raw 192-byte `struct os_perf_report`.
No host CLI command currently sends operation 8. In-image diagnostics
(`apps/thermal-perf/accel-rates.c`) submit commands directly between jobs.

## Refusals, interruptions, and faults

A switch requires fresh NORMAL temperatures on all five sensors and a ready
owner for each selected block. A busy mailbox rejects overlapping commands.

- **Partial progress on refusal.** The service stops at the first failed or
  refused step and performs no automatic rollback, so earlier blocks can stay
  at their new points.
- **Thermal interruption.** Any thermal level change during a switch cancels
  remaining steps and invalidates cached readbacks. Request a fresh `READ`
  before issuing another `SWITCH`.
- **Terminal fault.** A retained clock or performance failure closes the
  mailbox (`MAILBOX_CLOSED`) and publishes `STOPPED` with `STEP_FAILED`,
  `state = 1`, unknown mode, and `read_ok = 0`. Callers must check for this
  terminal report before waiting on a command number. Uncertain resources stay
  retained ([designs/performance-modes.md#os-integration](designs/performance-modes.md#os-integration)).

## Per-block limits

- **GPU.** Live switching requires acknowledged firmware idle and exclusive
  `DCDC4` and `PERI0` ownership. Voltage rises before frequency increases and
  falls after frequency decreases, and firmware clock publication plus idle
  cancellation finish before jobs resume ([gpu-performance.md](designs/gpu-performance.md)).
- **NPU.** Retuning requires local stop within the shared 1.5 s hold window
  while PLL and power ownership stay held. A mode switch leaves the NPU stopped
  at its new rate, and the caller's reopen path starts the next inference. The
  resident NPU queue cannot reopen after CLOSE.
- **Thermal override.** Under `THROTTLE`, bin-4 CPU clocks step to intermediate
  or floor points based on cause and temperature, then return to their
  pre-throttle points at `NORMAL` ([cpu-clock.md#the-thermal-policy-selects-operating-points](cpu-clock.md#the-thermal-policy-selects-operating-points)).
