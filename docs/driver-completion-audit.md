# Driver writes require independent completion evidence

The linked inventories cover the driver tree at the audited revision
`b35fe342e` (243 tracked files under `drivers/`, including 213 C files).
They record the register-writing functions, their manual or pinned vendor
contract, and the wait in that revision. They also trace native callbacks to
their memory barriers and required inter-write delays. Files that delegate
completion or contain no register writes are listed explicitly. The counts and
coverage apply to that revision. Review the selected build and its owner
binding for current paths.

| Inventory | Files | C files | Driver directories |
| --- | ---: | ---: | --- |
| [I/O](driver-completion-io.md) | 63 | 61 | ADC, audio, Bluetooth, I2C, networking, pin control, PWM, RTC, SPI, UART, watchdog |
| [Media](driver-completion-media.md) | 45 | 35 | Camera, display, video, deinterlacing, G2D |
| [Accelerators](driver-completion-accelerators.md) | 76 | 70 | GPU, NPU, DMA, IOMMU, cryptographic engine |
| [Clocks, power, storage and interconnects](driver-completion-power.md) | 59 | 47 | Clock, DRAM, power, thermal, storage, PCIe, USB |

The [driver validation guide](driver-validation.md) defines the review and
fixture requirements. Source inspection and host models establish software
ordering and failure behavior. Physical timing, engine drain and repeated board
operation require separate qualification.

The [CPU clock driver](../drivers/clock/a733_cpu_clock.c) waits for UPDATE to
clear before comparing N, then checks PLL lock independently. Its native
adapters use a Data Synchronization Barrier (DSB) and observe boot0's minimum
20 µs interval between staging N and requesting UPDATE. The recorded
[stale-readback check](../checks/register-latency.py) exercises repeated raises
and lowers at three modeled latencies. Its negative cases expose premature
verification and early capture of N. The recorded
[native adapter check](../checks/os-cpu-clock-native.py) executes compiled
writes with posted stores. Removing the barrier leaves a store outstanding
when the callback returns.

The shared [C](../checks/register_latency.h) and
[Python](../checks/register_latency.py) register effect preserves pending status
and stale fields until explicit virtual time reaches completion. Register reads
do not advance it. Separate effects represent independent acknowledgments,
such as UPDATE completion followed by PLL lock. The Python helper also queues
CPU-side posted writes until explicit transaction completion.
Device-nGnRE permits early write acknowledgment. The model can represent a
store acknowledged at the CPU before it reaches the peripheral and a separate
delay before the peripheral applies it. Test the completion evidence required
by the dependent operation at each boundary.

The component inventories link the recorded software checks and their limits.
The [driver timing audit](status/driver-realtime-audit.md) links current
owner bindings, finite board demonstrations and remaining integration work.
For each changed owner, follow the current build through completion or timeout
to buffer publication and retirement. Use the existing fixtures to cover late
or lost completion before adding a board case. A successful wake alone leaves
engine drain and DMA visibility to be verified at the relevant boundary.
