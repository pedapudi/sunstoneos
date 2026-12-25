# Driver writes require independent completion evidence

The four inventories below audit `drivers/` at revision `b35fe342e` (243
tracked files, including 213 C files). Each inventory maps register-writing
functions to their manual or vendor completion contract, traces native MMIO
callbacks to their barriers and inter-write holds, and lists files without
independent hardware-completion protocols. All inventories apply [the driver
validation rules](driver-validation.md) for `DSB SY` barriers, `Device-nGnRE`
early acknowledgment, 24 MHz floor-rounded minimum holds and deferred-register
models. Source review and host models establish software ordering only, leaving
physical timing, engine drain and repeated board runs to hardware qualification.

| Inventory | Files | C files | Driver directories |
| --- | ---: | ---: | --- |
| [I/O](driver-completion-io.md) | 63 | 61 | ADC, audio, Bluetooth, I2C, networking, pin control, PWM, RTC, SPI, UART, watchdog |
| [Media](driver-completion-media.md) | 45 | 35 | Camera, display, video, deinterlacing, G2D |
| [Accelerators](driver-completion-accelerators.md) | 76 | 70 | GPU, NPU, DMA, IOMMU, cryptographic engine |
| [Clocks, power, storage and interconnects](driver-completion-power.md) | 59 | 47 | Clock, DRAM, power, thermal, storage, PCIe, USB |

## Shared primary references

All four inventories cite these pinned references (cached under
`~/.cache/sunstoneos/sources/` and pinned in [sources.lock.json](../sources.lock.json))
unless a subsystem manifest is named locally.

- **A733 User Manual V1.00.** Source-lock key `a733-user-manual-1.00`, PDF
  SHA-256 `cdd77e5779d3c69d41b5f237f3db3db51c67fdf0f3aca9a2eedc77d9420f248d`,
  cached text `camera-research/A733_User_Manual_V1.00.txt`.
- **Orange Pi Linux kernel.** Revision `2ac08e8c7cdc28abbdc5c9a9dd812f887ae9c79f`.
- **Orange Pi U-Boot.** Revision `b791be842935b27268ae3d00e943a9075495f30a`.
- **Barrier shorthand.** In the inventory tables, `DSB both` means `DSB SY;
  access; DSB SY` and `DSB after` means `access; DSB SY` ([a733_mmio.h](../include/a733_mmio.h)).

## Reference example and current bindings

The [CPU clock driver](../drivers/clock/a733_cpu_clock.c) illustrates the
required pattern. Its native adapters bracket writes with `DSB SY`, observe
boot0's 20 µs hold between staging `N` and setting `UPDATE`, wait for `UPDATE`
to clear before reading `N`, and check PLL lock separately.
[`checks/register-latency.py`](../checks/register-latency.py) exercises delayed
readback across three latencies, and
[`checks/os-cpu-clock-native.py`](../checks/os-cpu-clock-native.py) verifies
compiled posted-write barriers (removing `DSB` leaves a store outstanding on
return).

For current OS owner bindings, interrupt waits and board demonstrations, see
the [driver real-time audit](status/driver-realtime-audit.md). For any changed
owner, verify the selected build through completion or timeout to buffer
publication and DMA retirement.
