# OS image on a virtual board in QEMU

**Status.** Implemented with emulator evidence.

The boot check configures the A733 OS build and takes its source list from
the linked image. It replaces the platform entry and hardware providers
with implementations from [the virtual board](../qemu-os-board.md). The
eight-core QEMU machine admits a version 3 bench contract and mounts a
FAT32 image from RAM. It exercises startup through the first application
task, supervision and fault reporting. Disabling all four
[selectable device groups](../os-image.md#choosing-device-support) in
`boot.txt` removes four tasks at application entry on the same image.
Several cases also open a modeled
RAM card through the SD owner to exercise storage admission and task
placement.

The ROM, boot0, stage 2, physical DRAM and the actual watchdog are outside
the emulator's scope. The virtual platform also substitutes for A733 EL3
entry and secondary-core startup. The QEMU suite uses instruction-counted
guest time on one host thread. Guest delays and host build or run time
measure different things, and neither gives a physical boot time or
multicore latency figure.

Each case fails if a task's precise-wait slot registration is refused.
[The link check](../../checks/deadline-owners.py) also derives the required
slot count from each image's linked code.

## Capabilities

| Capability | Status | Key figure | Evidence and design |
| --- | --- | --- | --- |
| OS start to the first application task | host-tested | 8 s host check duration in the cited run | `qemu-os-boot-cases` in [qemu-os-boot.jsonl](../evidence/qemu-os-boot.jsonl) |
| Thermal, PMIC and supervision faults | host-tested | sensor lost ends the run after 5 s | same record |
| Latency CPU control | host-tested | reaches main entry, ends with failure `0xb03` | same record |
| Applications that need the CPU clock owner, DMA, GPU, NPU, USB host or C++ runtime | open | not modeled | `qemu-os-boot-unmodeled-applications` (not run) |

## Open work

1. Model the CPU clock owner so the latency CPU control passes; it reaches its main entry and ends with failure `0xb03` because the clock owner's record lacks the top operating points.
2. Model the DMA controller and the CPU return (`apps/os/cpu-return.c`), which latency-with-DMA, `cpu-npu-load` and `cpu-reliability` need.
3. Model the GPU and NPU services for `queue-add`, `gpu-fast` and `gpu-lifecycle`.
4. Model the USB host, Type-C and class services for `usb-input`, `usb-serial` and `usb-camera`.
5. Model the C++ runtime, speech services and CPU clock owner so the external mimus application runs.

## Evidence

The evidence records describe emulator cases and their scope.

<!-- evidence-table:begin -->
2 records in `docs/evidence/qemu-os-boot.jsonl`; run `tools/evidence.py sync` to regenerate this table.

| Entry or record | Date | Port | Image | Outcome | Verdict | Measurements |
| --- | --- | --- | --- | --- | --- | --- |
| `qemu-os-boot-cases` | 2026-11-01 |  | `` | not-run | passed | check_duration 8 s, zero_deadline_failure_code 1879 code, sensor_late_answer 900 ms, sensor_lost_timeout 5 s, service_fault_report_bound 1 s, resident_watchdog 4 s, transport_stall_after_ready 100 ms, usb_ready_delay 30 ms, stall_status 5 |
| `qemu-os-boot-unmodeled-applications` | 2026-11-01 |  | `` | not-run | inconclusive |  |
<!-- evidence-table:end -->
