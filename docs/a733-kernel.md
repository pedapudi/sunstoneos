# Physical FreeRTOS startup and bounded recovery

The `a733-kernel-check` image boots FreeRTOS on the primary Cortex-A55 core
under an EL3 secure monitor ([platform/a733/monitor.c](../platform/a733/monitor.c),
[platform/a733/platform.c](../platform/a733/platform.c)). It runs the same
queue, preemption and floating-point context check (`checks/kernel.c`) used by
the QEMU foundation, then returns to the boot ROM's USB recovery mode (FEL) so
the host can read the DRAM result log at `0x42000000`.

This single-core returning check is separate from the resident eight-core OS
([a733-smp-cached.md](a733-smp-cached.md)). In `tools/check-a733-kernel.py`,
chained `--warm-return` arguments bind each returning ROM instance to the
previous record after initial DDR training so consecutive returning probes do
not need DDR retraining.

## Execution and recovery

The image loads at `0x41000000`. The EL3 monitor invalidates instruction and
data caches before entering C, keeps two GICv3 security states (`GICD_CTLR.DS`
clear), disables unrelated SPIs, assigns the Non-secure physical timer (PPI 30)
to Group 1 and configures the Secure physical timer (PPI 29) as a Group 0 FIQ
to EL3 firing after 48,000,000 ticks (2 s at 24 MHz). Because EL1 cannot mask
an EL3 FIQ, an EL1 stall returns control to the monitor. This recovery path
depends on the CPU, counter and GIC and requires an independent hardware
watchdog for full fault tolerance.

Before entering EL1 on physical builds, `monitor_init()` restores MBUS from the
ROM's 400 MHz to boot0's 600 MHz (`include/a733_el3_mbus.h`, logging `MBUS ...`
if changed or skipped) and executes the vendor cold-boot security writes
(`include/a733_el3_security.h`). Under `SUNSTONE_MONITOR_COUNTERS`, it also
copies `PMCR_EL0.N` into `MDCR_EL2.HPMN` for EL1 PMU access.

A returning physical monitor requires both affinity-routing bits (`ARE_S` and
`ARE_NS`) already set in `GICD_CTLR` (the A733 ROM enters with `0x37`). Missing
either bit returns status 4 before any GIC write because Arm
[IHI 0069G](https://documentation-service.arm.com/static/601412d54ccc190e5e681269)
section 12.9.4 makes clearing an enabled `ARE` bit unpredictable. The secure
QEMU target (`a733-kernel-model`, compiled with `MONITOR_QEMU=1`) allows cold
startup with `ARE` clear, enables affinity routing, keeps those bits on cleanup
and exits through semihosting.

At Non-secure EL1, `platform_init()` identity-maps peripherals as Device-nGnRnE
and the first 128 MiB of DRAM as write-back cacheable memory (leaving
`0x42000000` non-cacheable for the monitor and ROM). Because the table walker
uses cacheable walks while `platform_init()` writes descriptors with the cache
off, it runs `a733_cpu_coherence_flush()` over both table pages before the
first write and after the last write before installing `TTBR0_EL1`. The
[memory qualification image](memory-qualification.md) extends this map across
remaining DRAM as non-executable write-back blocks. Under dual security states,
Non-secure EL1 exposes 16 priorities with an unmasked `ICC_PMR_EL1` readback of
`0xf0`.

## A successful return requires verified monitor interrupt cleanup

On completion, timeout or exception, `finish()` masks exceptions, stops both
timers and calls `restore_interrupts()` across three 100 ms windows (disable
distributor delivery, clear owned timer PPIs 29 and 30 and restore CPU0 local
bank, then restore SPI enable banks and `GICD_CTLR` while preserving enabled
`ARE` bits and `SRE`). Readbacks share each phase's deadline and compare
against the Secure values saved before initialization, avoiding assumptions
about unimplemented PPI or priority bits (Arm IHI 0069G sections 12.9.4, 12.11.8
and 12.11.12).

If any cleanup wait expires or readback differs, `finish()` overrides the
outcome with status 6 and writes the original status (0, 2, 3, 4 or 5) to
`replaced_status` at result offset 120. The monitor still requests ROM reset so
the host can read the result, while `tools/check-a733-kernel.py` refuses status
6 and retains board ownership.

`checks/a733-monitor-are.py` executes the compiled `monitor.c` under Unicorn
across 32 modeled cases (ARE admission refusals, write-one-to-set/clear banks,
stuck `RWP`, dropped restore writes, deadline expiry, MBUS restore and
cold-boot security writes). On the nine-bank nominal fixture, verified cleanup
runs 445 instructions and 33 MMIO reads (26 MMIO writes unchanged).

## Physical results

On 2026-10-15, the 24,544-byte raw image (raw SHA-256
`fc204fa9819d9da61113de31953fd7c8f3d0a9da4dd34388ed297d017b4a3313`, ELF SHA-256
`f79953087cc5a012da3c2a7dccd9628501f356e02f4b58278b470a698ae32128`, secure QEMU
ELF SHA-256 `aeaa6c680cb8d71cf5f90f2f52af9f5ec5421379a24aade350701dd720b637e0`)
passed two single-trial board runs with no storage writes.

| Case | Observation | Scope established |
| --- | --- | --- |
| Forced stall | EL1 masked exceptions and stalled, and EL3 captured PPI 29 after 2.000027 s and returned to FEL | EL3 secure-timer recovery from an EL1 stall |
| Kernel | 100 queue exchanges in 100 ticks in 0.100423 s with background work and FP checks | Timer preemption, blocking wakeup and FP context on core 0 |

Raw evidence directories live under `~/.cache/sunstoneos/evidence/`
(`kernel-20261015-230456` for forced stall, `kernel-20261015-230508` for kernel
and emulator logs, `monitor-are-20261018/` and
`~/.cache/sunstoneos/build/cpu-monitor-cleanup-1024/` for host monitor checks).
Verified cleanup in the updated monitor has host model evidence only and has
not been rerun on hardware.

## Build and run the affected check

Configure a build directory with `tools/configure.py` ([build.md](build.md)),
then build the board image and secure emulator model.

```sh
cache="$HOME/.cache/sunstoneos"
cmake --build "$cache/build/qemu-virt" --target a733-kernel-check a733-kernel-model -j 8
/usr/lib/llvm-21/bin/llvm-objcopy -O binary \
  "$cache/build/qemu-virt/a733-kernel-check.elf" \
  "$cache/build/qemu-virt/a733-kernel-check.bin"
```

Run the physical check after DDR initialization and FEL preparation
([boot.md](boot.md)), or run the secure QEMU model on the host (add
`-device loader,addr=0x42000050,data=1,data-len=8` for the forced-stall case,
expecting exit status 2).

```sh
python3 tools/check-a733-kernel.py --fel "$cache/build/sunxi-a733/sunxi-fel" --mode timeout
python3 tools/check-a733-kernel.py --fel "$cache/build/sunxi-a733/sunxi-fel" --mode kernel

"$cache/host/usr/bin/qemu-system-aarch64" \
  -machine virt,secure=on,virtualization=on,gic-version=3 \
  -cpu cortex-a55 -smp 1 -m 128M -nographic -monitor none -serial none \
  -semihosting-config enable=on,target=native \
  -device loader,file="$cache/build/qemu-virt/a733-kernel-model.elf",cpu-num=0
```

QEMU's architectural counter rate differs from the board's 24 MHz declaration,
so emulator durations do not measure board timeouts.
