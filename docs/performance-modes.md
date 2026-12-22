# Performance modes

The optional performance service selects vendor operating points for the
CPU domains, the live GPU and, after local stop, the NPU. **High**, the
default, selects the highest point for the chip's speed bin. **Low** selects the fastest point
at the lowest vendor voltage. Thermal limits override either selection.
GPU switching requires the GPU service and its exclusive rail authority.

The OS links the service in every image and enables it for bin 4.
[GPU](designs/gpu-performance.md#bench-comparison) and
[NPU](designs/npu-lifecycle.md#compare-npu-clocks-between-local-stops)
diagnostics each switched from High to Low and back on a board. GPU
firmware stayed running. The NPU stopped locally before each change.
[Combined switching during recognition](board-runbooks/performance-modes.md)
and recovery from an interrupted switch still need qualification.

## The two modes

An operating point is a clock rate with the supply voltage it runs at. The
points below are those of speed bin vf0400, which both development boards
carry. The DSU (the shared L3 cache and snoop unit of the eight cores) follows
the two CPU clusters; you never select it.

| Block | High | Low |
| --- | --- | --- |
| Cortex-A55 cores (CPU-L) | 1794 MHz, 1000 mV | 1196 MHz, 800 mV |
| Cortex-A76 cores (CPU-B) | 2002 MHz, 1050 mV | 1404 MHz, 800 mV |
| DSU | 1274 MHz, 1000 mV | 910 MHz, 800 mV |
| GPU | 1008 MHz, 960 mV | 600 MHz, 800 mV |
| NPU | 852 MHz, 800 mV | 492 MHz, 800 mV |

The performance table contains only bin 4. Other bins use the separate
CPU clock startup path. It raises clusters where reviewed points exist and
exposes no runtime mode switch. [The design](designs/performance-modes.md)
gives the source of every point.

## Images that have the service

Every OS image has the service. It starts on a chip whose speed bin has
performance modes (`os_cpu_perf_modes` in `apps/os/cpu.c`). The CPU boot
switch requests the top points after all five sensors have valid readings and
the policy is NORMAL. If this admission stays blocked for 500 ms, the service
enters runtime command handling without issuing the boot request. The GPU and
NPU select their startup points when opened. The current image selects High
at boot. Low is available through a runtime request. [CPU clocks](cpu-clock.md#the-speed-bin-bounds-the-operating-points),
[OS service](os-image.md#performance-mode-service-usb0-operation-8)

## Switching from the host

No host command sends operation 8. The GPU and NPU lifecycle diagnostics
submit commands directly to the OS owner between jobs. A host switch needs a sender written against the report layout in
`apps/os/perf.h` and the request rules in
[the OS service](os-image.md#performance-mode-service-usb0-operation-8).

## When a switch is refused or stops

The owner needs fresh NORMAL temperatures and a ready service for each
selected block. A busy mailbox rejects a new command. The diagnostics post
once and poll the report for at most five seconds. The NPU must stop within
the shared 1.5 s hold interval.

A clean refusal can leave a mix of old and new settings. The OS makes no
automatic rollback. Thermal interruption cancels the rest of a switch and
invalidates the cached readings. A fresh readback is required before
another switch.

A terminal clock or performance fault closes command admission. The OS
can still answer reports. A stable STOPPED result with STEP_FAILED and
state 1 ends the wait, even if the command number has yet to appear.
The owner retains uncertain resources. A watchdog reset is not guaranteed.
See [failure handling](designs/performance-modes.md#os-integration).

## Limits

- **GPU.** The live owner switches only after acknowledged firmware idle,
  retaining DCDC4 and PERI0 ownership through the transition. Voltage rises
  before a frequency increase and falls after a decrease. Firmware clock
  publication and idle cancellation complete before jobs resume. A healthy
  CLOSE removes readiness. Uncertain state keeps the GPU resources reserved. See [the GPU design](designs/gpu-performance.md).
- **NPU.** Retuning requires local stop. Its PLL and power ownership remain
  retained, and each command has a fixed deadline independent of the finite
  application's deadline. A performance command leaves the NPU stopped at its selected rate. Starting
  another inference requires the NPU caller's own reopen path.
- **Thermal limits.** Under THROTTLE the bin-4 CPU driver selects
  intermediate points or the floor according to the cause and temperature.
  NORMAL restores the points applied before throttling. A mode switch that
  thermal policy interrupted must be requested again. [Thermal clock order](cpu-clock.md#the-thermal-policy-selects-operating-points)
