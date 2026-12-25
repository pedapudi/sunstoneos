# OS image on a virtual board in QEMU

**Status.** Implemented with emulator evidence (`checks/qemu-os-boot.py`).

The boot check configures the A733 OS build, extracts the linked OS source
list and replaces A733 platform entry and hardware providers with the virtual
board in [docs/qemu-os-board.md](../qemu-os-board.md). The eight-core QEMU
`virt` machine admits a version-3 bench contract, mounts a RAM-backed FAT32
volume and runs startup through the first application task, service
supervision and fault reporting. Disabling all four
[selectable device groups](../os-image.md#choosing-device-support) in
`boot.txt` removes four tasks before application entry on the same image.
Selected cases also open a modeled RAM card through the SD owner to exercise
storage admission and task placement.

The boot ROM, `boot0`, stage 2, physical DRAM, A733 EL3 entry, secondary-core
power sequencing and the hardware watchdog lie outside the emulator's scope.
The suite runs under instruction-counted guest time on a single host thread,
so guest timestamps and host runtimes provide no physical boot-time or
multicore latency measurements.

Every case fails if any task's precise-wait slot registration is refused.
The [link check](../../checks/deadline-owners.py) independently derives the
required slot count from each linked image.

## Capabilities

| Capability | Status | Key figure | Evidence and design |
| --- | --- | --- | --- |
| OS start to the first application task | host-tested | 8 s host check duration in the cited run | `qemu-os-boot-cases` in [qemu-os-boot.jsonl](../evidence/qemu-os-boot.jsonl) |
| Thermal, PMIC and supervision faults | host-tested | lost sensor ends the run after 5 s guest time | same record |
| Latency CPU control | host-tested | reaches main entry and ends with failure `0xb03` | same record |
| Applications requiring the CPU clock owner, DMA, GPU, NPU, USB host or C++ runtime | open | unmodeled | `qemu-os-boot-unmodeled-applications` (not run) |

## Open work

1. Model the CPU clock owner so latency CPU control passes instead of stopping
   with failure `0xb03` when the clock record lacks top operating points.
2. Model DMA0 and the stop supervisor (`apps/os/cpu-return.c`) for
   `latency-dma`, `cpu-npu-load` and `cpu-reliability`.
3. Model the GPU and NPU services for `queue-add`, `gpu-fast` and
   `gpu-lifecycle`.
4. Model the USB host, Type-C and class services for `usb-input`, `usb-serial`
   and `usb-camera`.
5. Model the C++ runtime, speech services and CPU clock owner so the external
   `mimus` application boots in QEMU.

## Evidence

The evidence records describe emulator cases and their scope.
